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

// Machines by text, and programs, rules and facts by chance, for the laws of a machine.

#pragma once

#include <memoria/circuit/machine.hpp>
#include <memoria/deem/library.hpp>
#include <memoria/sql/datalog.hpp>

#include "tell.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <regex>
#include <set>
#include <string>
#include <vector>

using namespace memoria;
using circuit::Machine;
using circuit::Word;
using Lines = std::vector<std::string>;

// The end of what is said of a circle through negations that `circular` would allow.
inline const std::string IF_MEANT = "\n  If it is meant so, each relation on it is declared `circular`, and what the rules do not decide is in the gap";

// What the texts of a story with facts as values are read with.
inline std::optional<ee::Program>& lent()
{
    static std::optional<ee::Program> is;
    return is;
}

inline ee::Program read(const std::string& text)
{
    auto p = sql::parse_datalog(text, "t.dl", lent() && text.contains("fact ") ? &*lent() : nullptr);
    if (!p) FAIL(p.error().message());
    return std::move(*p);
}

// A type with these rules, or with the first `most` of them. Facts are no part of one.
inline std::shared_ptr<const circuit::MachineType> type_of(const ee::Program& p, size_t most = ~size_t{0})
{
    auto m = std::make_unique<Machine>();
    if (auto d = m->declare(p); !d) FAIL(d.error().message());
    for (const auto& r: p.rules) {
        if (r.body.empty() || most-- == 0) continue;
        if (auto a = m->add(r, "t.dl"); !a) FAIL(a.error().message());
    }
    auto t = circuit::MachineType::make(std::move(m));
    if (!t) FAIL(t.error().message());
    return std::move(*t);
}

// MEMORIA_TEST_TYPED=1: the machines of the texts are of types.
inline bool typed()
{
    static const bool is = std::getenv("MEMORIA_TEST_TYPED") != nullptr;
    return is;
}

// A machine by text.
struct Body {
    std::unique_ptr<Machine> own;
    Machine& m;

    explicit Body(const std::string& text): Body(read(text), typed()) {}
    Body(const ee::Program& p, bool typed): own(typed ? std::make_unique<Machine>(type_of(p)) : std::make_unique<Machine>()), m(*own)
    {
        if (!typed) {
            if (auto d = m.declare(p); !d) FAIL(d.error().message());
        }
        for (const auto& r: p.rules) {
            if (typed && !r.body.empty()) continue;
            auto a = m.add(r, "t.dl");
            if (!a) FAIL(a.error().message());
        }
    }
    // The first rule of the text that is refused; its message.
    static std::string refused(const std::string& text)
    {
        const auto p = read(text);
        Machine m;
        if (auto d = m.declare(p); !d) return std::string(d.error().message());
        for (const auto& r: p.rules) {
            if (auto a = m.add(r, "t.dl"); !a) return std::string(a.error().message());
        }
        return "taken";
    }
    std::string rule(const std::string& text, int w = 1)
    {
        for (const auto& r: read(text).rules) {
            if (w > 0) {
                if (auto a = m.add(r, "t.dl"); !a) return std::string(a.error().message());
            }
            else if (auto a = m.remove(r, "t.dl"); !a) return std::string(a.error().message());
        }
        return "";
    }
    // Facts, as the program's text has them, and a step.
    void step(int64_t time, const std::string& facts = "", const std::string& gone = "")
    {
        CHECK(rule(gone, -1) == "");
        CHECK(rule(facts) == "");
        auto r = m.step(time);
        if (!r) FAIL(r.error().message());
    }
    std::string text(size_t rel, std::span<const Word> row)
    {
        std::string s;
        for (size_t i = 0; i < row.size(); i++) {
            const auto k = m.declared().rels[rel].attrs[i].kind;
            s += (i ? " " : "") + (k == ee::Kind::symbol ? std::string(m.symbols().text(row[i])) : std::to_string(flow::int_of_word(row[i])));
        }
        return s;
    }
    Lines rows(const std::string& rel)
    {
        const int r = m.declared().find_rel(rel);
        REQUIRE(r >= 0);
        Lines out;
        m.rows(size_t(r), [&](auto row) { out.push_back(text(size_t(r), row)); });
        std::ranges::sort(out);
        return out;
    }
    Lines actions()
    {
        Lines out;
        m.actions([&](size_t r, auto row) { out.push_back(m.declared().rels[r].name + ": " + text(r, row)); });
        std::ranges::sort(out);
        return out;
    }
};

using Row = std::vector<int64_t>;
using Set = std::set<Row>;

struct RandomAtom {
    char sign{};
    std::string rel;
    std::vector<std::string> args;
    bool negated{};
};
struct RandomRule {
    size_t phase;
    RandomAtom head;
    std::vector<RandomAtom> body;
    std::string condition;
    uint64_t number{};              // the machine's

    static std::string text(const RandomAtom& a, bool plain)
    {
        std::string s = a.negated ? "!" : "";
        s += a.sign ? (plain ? std::string(a.sign == '+' ? "in_" : "out_") : std::string(1, a.sign)) : "";
        s += a.rel + "(";
        for (size_t i = 0; i < a.args.size(); i++) s += (i ? ", " : "") + a.args[i];
        return s + ")";
    }
    // `plain`: for a run, `+r` a relation in_r.
    std::string text(bool plain) const { return text(head, plain) + " :- " + body_text(body, plain) + "."; }
    std::string body_text(const std::vector<RandomAtom>& body, bool plain) const
    {
        std::string s;
        for (size_t i = 0; i < body.size(); i++) {
            RandomAtom a = body[i];
            if (plain && a.sign) {
                a.rel = (a.sign == '+' ? "came_" : "went_") + a.rel;
                a.sign = 0;
            }
            s += (i ? ", " : "") + text(a, plain);
        }
        return s + condition;
    }
};

inline const std::vector<std::string> STATES{"s", "r"}, EVENTS{"e", "f"}, TIMERS{"t"}, ACTIONS{"a"}, DERIVED{"d", "g", "h"}, INPUTS{"i"};
inline const std::string PHASES[] = {"one", "two", "three"};
inline const std::map<std::string, std::string> SYS{{"sys_fired", "(phase: symbol, rule: number, came: number, went: number)"},
                                             {"sys_changed", "(phase: symbol, relation: symbol, came: number, went: number)"}};

struct Dice {
    std::mt19937_64 rnd;
    size_t operator()(size_t n) { return size_t(rnd() % n); }
    const std::string& of(const std::vector<std::string>& v) { return v[(*this)(v.size())]; }
};

inline RandomRule random_rule(Dice& dice, size_t phases)
{
    RandomRule r{dice(phases), {}, {}, {}};
    std::vector<std::string> bound;
    const std::string vars[] = {"x", "y", "z"};
    const auto term = [&](bool only_bound) -> std::string {
        if (!only_bound && dice(10) == 0) return "_";
        if (dice(8) == 0 || (only_bound && bound.empty())) return std::to_string(dice(4));
        return only_bound ? bound[dice(bound.size())] : vars[dice(3)];
    };
    const size_t n = 1 + dice(3);
    for (size_t i = 0; i < n; i++) {
        RandomAtom a;
        const size_t k = i ? dice(12) : dice(8);        // most have something that says when
        a.rel = k < 3 ? dice.of(EVENTS) : k < 4 ? dice.of(TIMERS) : k < 8 ? dice.of(STATES) : k < 9 ? dice.of(INPUTS) : dice.of(DERIVED);
        if (k >= 4 && dice(4) == 0) a.sign = dice(2) ? '+' : '-';
        a.args = {term(false), term(false)};
        for (const auto& v: a.args) {
            if (!std::isdigit(uint8_t(v[0])) && v != "_") bound.push_back(v);
        }
        if (dice(9) == 0) {             // what the phases did
            a.sign = 0;
            if (const size_t which = dice(3)) {
                a.rel = which == 1 ? "sys_fired" : "sys_changed";
                a.args.insert(a.args.begin(), 2, "_");
            }
            else {
                a.rel = "sys_unanswered_" + (dice(4) ? dice.of(EVENTS) : "t");
            }
        }
        r.body.push_back(std::move(a));
    }
    if (dice(3) == 0) {
        RandomAtom a;
        const size_t k = dice(4);
        a.rel = k == 0 ? dice.of(EVENTS) : k < 3 ? dice.of(STATES) : dice.of(DERIVED);
        a.negated = true;
        a.args = {term(true), term(true)};
        r.body.push_back(std::move(a));
    }
    const size_t k = dice(15);
    const auto value = [&] {
        const std::string t = term(true);
        return dice(4) == 0 ? "(" + t + " + 1) % 4" : t;
    };
    r.head.args = {value(), value()};
    if (k < 5) {
        r.head.rel = dice.of(DERIVED);
    }
    else if (k < 7 || k == 14) {
        r.head.rel = "a";
    }
    else if (k < 11) {
        r.head.rel = dice.of(STATES);
        r.head.sign = dice(2) ? '+' : '-';
    }
    else if (k < 12) {
        r.head.rel = dice.of(EVENTS);
        r.head.sign = '+';
    }
    else {
        r.head.rel = "t";
        r.head.sign = dice(5) ? '+' : '-';
        r.condition = ", now(n)";
        r.head.args[0] = "n + " + std::to_string(1 + dice(3));
    }
    return r;
}

inline Set rows_of(const Machine& m, const std::string& rel)
{
    Set s;
    m.rows(size_t(m.declared().find_rel(rel)), [&](auto row) { s.insert(Row{flow::int_of_word(row[0]), flow::int_of_word(row[1])}); });
    return s;
}

// The tree is in the user's terms: each node's children are what its rule asks, by relation and sign. That the
// rows are right is the circuit's test.
inline size_t explained(Machine& m, size_t relation, std::span<const Word> row)
{
    using circuit::Reason;
    auto e = m.why(relation, row);
    if (!e) FAIL(e.error().message());
    REQUIRE(e->whole);
    REQUIRE(e->nodes[0].relation == relation);
    std::string tree;
    for (const auto& n: e->nodes) {
        tree += std::format("{} {} {}{}", n.parent, int(n.kind), n.change ? std::string(1, n.change) : "", n.relation ? m.declared().rels[*n.relation].name : n.what);
        for (const auto& w: n.cells) tree += w ? " " + std::to_string(flow::int_of_word(*w)) : " _";
        tree += n.rule ? "  " + m.rule(n.rule)->text + "\n" : "\n";
    }
    INFO(tree);
    using Asked = std::multiset<std::string>;
    std::vector<Asked> there(e->nodes.size()), absent(e->nodes.size());
    for (size_t i = 1; i < e->nodes.size(); i++) {
        const Reason& n = e->nodes[i];
        REQUIRE(n.parent < i);
        REQUIRE(n.relation);
        if (n.kind == Reason::rival) continue;          // of a relation with a key, and no condition of the rule
        // A state's row that a wish of an earlier phase brought is shown as the wish.
        const bool wished = n.change == '+' && n.kind != Reason::absent && n.kind != Reason::given;
        (n.kind == Reason::absent ? absent : there)[n.parent].insert((n.change && !wished ? std::string(1, n.change) : "") + m.declared().rels[*n.relation].name);
        if (n.kind == Reason::again) {
            const Reason& s = e->nodes[n.same];
            REQUIRE((s.relation == n.relation && s.cells == n.cells && s.kind != Reason::again));
        }
    }
    size_t rules = 0;
    for (size_t i = 0; i < e->nodes.size(); i++) {
        const Reason& n = e->nodes[i];
        INFO("node " << i);
        if (n.kind != Reason::derived) {
            REQUIRE((there[i].empty() && absent[i].empty()));
            continue;
        }
        rules++;
        const auto told = m.rule(n.rule);
        REQUIRE(told);
        const auto rule = read(told->text).rules.at(0);
        const bool bound = rule.head.change == 'm';     // `may o(..) :- ..` fills a relation of its own
        REQUIRE((bound ? "may " : "") + rule.head.rel == m.declared().rels[*n.relation].name);
        REQUIRE((bound || rule.head.change == 0 || rule.head.change == n.change));
        Asked positive, negative;
        for (const auto& l: rule.body) {
            if (l.kind == ee::LitKind::constraint) continue;
            (l.kind == ee::LitKind::negation ? negative : positive).insert((l.atom.change ? std::string(1, l.atom.change) : "") + l.atom.rel);
        }
        // `+r(..)` that a wish brought is shown as the wish too.
        const auto plain = [](const Asked& a) {
            Asked out;
            for (const auto& s: a) out.insert(s.starts_with('+') ? s.substr(1) : s);
            return out;
        };
        if (std::ranges::any_of(m.declared().rels, [](const auto& r) { return r.open || r.circular || !r.key.empty(); })) {
            // Relations with two sides: what is not so, or may be, is a row of a relation of its own, and `gap` is two conditions.
            const auto names = [](std::initializer_list<const Asked*> of) {
                std::set<std::string> out;
                for (const auto* a: of) {
                    for (std::string s: *a) {
                        if (std::string_view("+-mgn").contains(s[0]) && s.size() > 1 && !s.starts_with("may ") && !s.starts_with("not ") && !s.starts_with("now")) s.erase(0, 1);
                        if (s[0] == '!') s.erase(0, 1);
                        out.insert(s.starts_with("may ") || s.starts_with("not ") ? s.substr(4) : s);
                    }
                }
                return out;
            };
            REQUIRE(names({&there[i], &absent[i]}) == names({&positive, &negative}));
            continue;
        }
        REQUIRE(plain(there[i]) == plain(positive));
        REQUIRE(absent[i] == negative);
    }
    return rules;
}

// Rules over d0 .. d4 above all, with recursions, negations, aggregates. `open`: there is an open state `o`.
inline std::string some_rule(Dice& dice, size_t phases, bool open = false)
{
    std::set<std::string> bound;
    const std::vector<std::string> own{"d0", "d1", "d2", "d3", "d4"}, others = open ? std::vector<std::string>{"e", "s", "i", "o", "o"} : std::vector<std::string>{"e", "s", "i"};
    const std::string vars[] = {"x", "y", "z", "w"};
    const auto args = [&](bool binds) {
        std::string l = "(";
        for (int c = 0; c < 2; c++) {
            const std::string v = dice(9) == 0 ? std::to_string(dice(4)) : dice(9) == 0 ? "_" : vars[dice(4)];
            if (binds && std::isalpha(uint8_t(v[0]))) bound.insert(v);
            l += (c ? ", " : "") + (binds || v == "_" || bound.contains(v) || std::isdigit(uint8_t(v[0])) ? v : "_");
        }
        return l + ")";
    };
    std::string body;
    const auto more = [&](const std::string& l) { body += (body.empty() ? "" : ", ") + l; };
    for (size_t i = 1 + (dice(3) ? 1 : dice(3)); i-- > 0;) {
        const std::string rel = dice(3) ? dice.of(own) : dice.of(others);
        std::string sign = (rel == "s" || rel == "o") && dice(5) == 0 ? dice(2) ? "+" : "-" : "";
        if (open && sign.empty() && (rel[0] == 'd' || rel == "o") && dice(8) == 0) sign = dice(2) ? "may " : "gap ";
        if (rel == "o" && sign == "+" && dice(2)) sign = "+!";
        more(sign + rel + args(true));
    }
    if (dice(4) == 0) more("!" + (dice(2) ? dice.of(own) : dice.of(others)) + args(false));
    bool drawn = false;
    if (const size_t k = dice(9); k == 1) {
        const std::string by = bound.empty() || dice(3) == 0 ? std::to_string(dice(9)) : *std::next(bound.begin(), ptrdiff_t(dice(bound.size())));
        more("n = pick p by " + by + " : { " + (dice(4) ? dice.of(own) : "s") + (dice(3) ? "(u, p)" : "(p, u)") + (dice(2) ? ", " + dice.of(own) + args(false) : "") + " }");
        bound.insert("n");
        drawn = true;
    }
    else if (k == 0) {
        more("n = count : { " + dice.of(own) + args(false) + (dice(2) ? ", " + dice.of(own) + "(_, v)" : "") + " }");
        bound.insert("n");
    }
    if (dice(6) == 0 && !bound.empty()) more(*bound.begin() + " < 3");
    const auto value = [&]() -> std::string {
        if (bound.empty() || dice(9) == 0) return std::to_string(dice(4));
        const std::string v = *std::next(bound.begin(), ptrdiff_t(dice(bound.size())));
        return dice(6) == 0 ? "(" + v + " + 1) % 4" : v;
    };
    const std::string first = value(), head = "(" + first + ", " + (drawn ? "u" : value()) + ")";
    if (open && dice(4) == 0) {
        static const std::vector<std::string> says{"+o", "+!o", "-o", "may o", "may o"};
        return ".phase " + PHASES[dice(phases)] + "\n" + dice.of(says) + head + " :- " + body + ".";
    }
    const size_t k = dice(12);
    return ".phase " + PHASES[dice(phases)] + "\n" + (k < 9 ? dice.of(own) : k < 10 ? "a" : k < 11 ? "+s" : "-s") + head + " :- " + body + ".";
}

// All that a machine tells, in texts: symbols may have other numbers. `ask`: what is on demand is asked for.
inline std::map<std::string, Lines> told(Machine& m, bool ask)
{
    std::map<std::string, Lines> out;
    const auto text = [&](size_t rel, std::span<const Word> row) {
        std::string s;
        for (size_t i = 0; i < row.size(); i++) {
            const auto& [name, k, type, record, domain] = m.declared().rels[rel].attrs[i];
            if (!record.empty()) {
                s += deem::circuit_text(m, m.declared(), record, k, row[i], true) + " ";
                continue;
            }
            s += (k == ee::Kind::symbol ? std::string(m.symbols().text(row[i])) : std::to_string(flow::int_of_word(row[i]))) + " ";
        }
        return s;
    };
    for (size_t r = 0; r < m.declared().rels.size(); r++) {
        const auto& is = m.declared().rels[r];
        Lines& l = out[is.name];
        m.rows(r, [&](auto row) { l.push_back(text(r, row)); });
        std::ranges::sort(l);
        if (m.has_sides(r)) {
            Lines& g = out["gap " + is.name];
            m.gap(r, [&](auto row) { g.push_back(text(r, row)); });
            std::ranges::sort(g);
        }
        if (is.demand && ask) {
            Lines& a = out["? " + is.name];
            const std::optional<Word> cells[] = {flow::word_of_int(1), std::nullopt};
            const auto st = m.ask(r, cells, [&](auto row) { a.push_back(text(r, row)); });
            if (!st) a.push_back(std::string(st.error().message()));
            std::ranges::sort(a);
        }
    }
    out["the rest"] = {std::to_string(m.wake().value_or(-1)), std::to_string(m.waiting()), std::to_string(m.time().value_or(-1)), std::to_string(m.newest())};
    return out;
}

struct Given {
    int64_t time{};
    std::vector<std::pair<std::string, int>> rules{};               // a text, and 1 or -1
    std::vector<std::tuple<std::string, Row, int>> facts{};
    std::vector<std::tuple<std::string, std::string, int>> programs{};      // rows of sys_program
    std::vector<std::tuple<std::string, int64_t, int>> budgets{};           // and of sys_budget
};

// What is refused is no matter: it is the same each time. How many rules that came were.
inline size_t give(Machine& m, const Given& g)
{
    size_t refused = 0;
    for (const auto& [text, w]: g.rules) {
        const auto rule = read(text).rules[0];
        if (w > 0) refused += !m.add(rule, "t.dl");
        else (void)m.remove(rule, "t.dl");
    }
    for (const auto& [rel, row, w]: g.facts) {
        const Word words[] = {flow::word_of_int(row[0]), flow::word_of_int(row[1])};
        REQUIRE(m.change(size_t(m.declared().find_rel(rel)), words, w));
    }
    for (const auto& [name, text, w]: g.programs) {
        const Word words[] = {m.symbols().intern(name), m.symbols().intern(text)};
        REQUIRE(m.change(size_t(m.declared().find_rel("sys_program")), words, w));
    }
    for (const auto& [rel, levels, w]: g.budgets) {
        const Word words[] = {m.symbols().intern(rel), flow::word_of_int(levels)};
        REQUIRE(m.change(size_t(m.declared().find_rel("sys_budget")), words, w));
    }
    return refused;
}

// The row, in the words of another machine with these relations.
inline std::vector<Word> in_words_of(Machine& to, Machine& from, const ee::RelDecl& rel, std::span<const Word> row)
{
    std::vector<Word> out(row.begin(), row.end());
    for (size_t i = 0; i < out.size(); i++) {
        if (rel.attrs[i].kind == ee::Kind::symbol) out[i] = to.symbols().intern(from.symbols().text(row[i]));
    }
    return out;
}

// Programs, rules and facts by chance: of one seed the same.
struct Story {
    Dice dice;
    size_t phases;
    bool traced;                        // rules ask why
    bool demand, open, keyed;           // keyed: d3 and d4 have a key, their rules labels, and what is over what changes
    bool circled;                       // d3 and d4 may be on a circle through a negation
    bool measured;                      // d2 keeps the least or the greatest of its numbers
    bool dated;                         // s and o are, and rules read their dates
    bool programmed;                    // some rules come by texts, as rows of sys_program
    bool budgeted;                      // budgets come and go, as rows of sys_budget
    std::map<std::string, std::string> programs{};      // the last of each name
    std::string decls{};
    std::vector<std::string> texts{};

    explicit Story(uint64_t seed): Story(seed, seed % 5 == 4) {}
    Story(uint64_t seed, bool asks): dice{std::mt19937_64(seed)}, phases(1 + dice(3)), traced(asks), demand(seed % 2), open(demand && seed % 3 == 0), keyed(demand && std::set<uint64_t>{3, 5, 9, 11}.contains(seed % 24)), circled(demand && std::set<uint64_t>{1, 3}.contains(seed % 11)), measured(demand && std::set<uint64_t>{6, 8}.contains(seed % 11)), dated(seed % 7 < 3), programmed(seed % 6 == 1), budgeted(seed % 4 == 1)
    {
        const auto declare = [&](const std::vector<std::string>& ns, const std::string& is) {
            for (const auto& n: ns) decls += ".decl " + n + "(x: number, y: number) " + is + "\n";
        };
        declare({"s"}, dated ? "state dated" : "state");
        if (!demand) declare({"r"}, "state");
        declare(demand ? std::vector<std::string>{"e"} : EVENTS, "event");
        if (open) declare({"o"}, dated ? "state open dated" : "state open");
        declare({"i"}, "input");
        declare({"a"}, "action");
        if (demand) {
            for (int d = 0; d < 5; d++) {
                const std::string is = keyed && d > 2 ? "key x" : dice(open ? 6 : 3) == 0 ? "demand" : "";
                declare({"d" + std::to_string(d)}, circled && d > 2 && is != "demand" ? is + " circular" : measured && d == 2 && is.empty() ? dice(2) ? "least y" : "greatest y" : is);
            }
        }
        else {
            declare(TIMERS, "timer");
            declare(DERIVED, "");
        }
        for (size_t p = 0; p < phases; p++) decls += ".phase " + PHASES[p] + "\n";
        for (int d = 0; demand && d < 5; d++) {
            if (dice(3) == 0 && !decls.contains(std::format("d{}(x: number, y: number) demand", d))) decls += std::format(".budget d{} {}\n", d, std::max<size_t>(circled && d > 2 ? 2 : 1, 1 + dice(3)));
        }
        if (budgeted) decls += "// Rows are as .budget is.\n";
        lent().reset();
        if (traced) lent() = read(decls + ASKS);
    }
    // For a test of two machines that did not get the rows at the same time.
    void undate()
    {
        decls = std::regex_replace(decls, std::regex(" dated\n"), "\n");
        dated = false;
        if (traced) lent() = read(decls + ASKS);
    }
    static const std::string& phase(size_t n) { return PHASES[n]; }
    // A text that names what asks why; its rule never fits.
    static constexpr const char* ASKS = ".decl asks(x: number)\n.output asks\nasks(1) :- sys_end(_, _, _, _), 1 > 2.\nasks(2) :- sys_would(_, _), 1 > 2.\n";
    // `+sys_trace(fact ..)`, and what reads the answers.
    std::string asking()
    {
        const std::string phase = ".phase " + PHASES[dice(phases)] + "\n", work = std::array{"1000", "1000", "7", "2"}[dice(4)];
        if (dice(4) == 0) {
            const std::vector<std::string> what{"e(x, y)", "i(x, y)", "s(x, y)", open ? "o(x, y)" : "s(y, x)", open ? "!o(x, y)" : "e(1, x)", demand ? "d1(x, y)" : "d(x, y)", "a(x, y)", demand ? "i(1, 1)" : "t(x, y)"};
            const std::vector<std::string> supposes{"+sys_suppose(fact e(x, 0), fact " + dice.of(what) + ", " + dice.of(std::vector<std::string>{"60", "60", "9"}) + ") :- " + (dice(2) ? "e(x, y)" : "now(_), i(x, y)"),
                                                    "+sys_would(id, fact s(x, y)) :- sys_supposing(id), s(x, y)", "a(x, y) :- sys_would(_, fact s(x, y))", "+s(x, 0) :- sys_supposed(fact e(x, _), \"done\")"};
            return phase + dice.of(supposes) + ".";
        }
        if (dice(6) == 0) {
            const std::vector<std::string> reads{"a(x, y) :- sys_end(_, fact s(x, y), _, _)", "a(n, 0) :- sys_step(_, _, _, _), n = count : { sys_step(_, _, _, _) }",
                                                 "+s(x, y) :- sys_step(_, fact " + std::string(demand ? "d1" : "d") + "(x, y), _, _)", "+sys_trace(g, 5) :- sys_end(_, g, \"cost\", _)"};
            return phase + dice.of(reads) + ".";
        }
        const std::string of = dice.of(demand ? std::vector<std::string>{"d0", "d1", "d2", "d3", "d4", "s", "e", "i"} : std::vector<std::string>{"d", "g", "h", "s", "r", "e", "t", "a"});
        const std::string is = open && dice(3) == 0 ? dice(2) ? "o" : "!o" : of;
        const std::string cells = std::array{"(x, y)", "(x, 1)", "(2, y)", "(1, 2)"}[dice(4)];
        const std::string when = dice(3) ? "now(_)" : "e(x, _)";
        const bool reads = is != "a" && (when == "now(_)" || dice(3)), bound = cells == "(1, 2)";
        return phase + "+sys_trace(fact " + is + (reads || bound ? cells : "(x, 1)") + ", " + work + ") :- " + when + (reads ? ", " + is + cells : is != "a" || bound ? "" : ", s(x, _)") + ".";
    }
    // What the phases did is told once a rule has asked, and then on, whether the rule is taken back or not: all ask from the beginning.
    std::unique_ptr<Machine> made() const
    {
        auto m = std::make_unique<Machine>();
        begin(*m);
        return m;
    }
    void begin(Machine& m) const
    {
        rules_of_all(m);
        REQUIRE(m.step(0));
    }
    void rules_of_all(Machine& m) const
    {
        REQUIRE(m.declare(read(decls)));
        if (traced) REQUIRE(m.declare(read(ASKS)));
        texts_of_rules(m);
        for (size_t p = 0; p < phases; p++) {
            std::vector<std::string> asks{"sys_fired(_, _, x, y)", "sys_changed(_, _, x, y)"};
            for (const auto& n: demand ? std::vector<std::string>{"e"} : EVENTS) asks.push_back("sys_unanswered_" + n + "(x, y)");
            if (!demand) asks.push_back("sys_unanswered_t(x, y)");
            // The first phase may not ask for the last of them.
            for (const auto& a: asks) (void)m.add(read(".phase " + PHASES[p] + "\na(x, y) :- now(_), " + a + ", x > 1000000.").rules[0], "t.dl");
        }
    }
    // What takes them, and a rule that names the relations.
    void texts_of_rules(Machine& m) const
    {
        if (programmed) {
            m.set_reader(deem::reader());
            const auto p = sql::parse_datalog(".phase one\na(x, y) :- now(x), y = 1, x > 1000000, sys_refused(_, _), sys_noted(_, _), dated sys_program(_, _, _, _).", "t.dl", &m.declared());
            REQUIRE(p);
            REQUIRE(m.declare(*p));
            REQUIRE(m.add(p->rules[0], "t.dl"));
        }
        if (budgeted) {
            const auto p = sql::parse_datalog(".phase one\na(x, y) :- now(x), y = 1, x > 1000000, sys_refused(_, _), dated sys_budget(_, _, _, _).", "t.dl", &m.declared());
            REQUIRE(p);
            REQUIRE(m.declare(*p));
            REQUIRE(m.add(p->rules[0], "t.dl"));
        }
    }
    // A type with the rules that ask, and with `more` of its own; one that is refused leaves what was made for it, and is to be given to another too.
    std::shared_ptr<const circuit::MachineType> type(Given& more)
    {
        auto of = std::make_unique<Machine>();
        rules_of_all(*of);
        for (size_t i = 5; i-- > 0;) {
            texts.push_back(rule());
            more.rules.emplace_back(texts.back(), 1);
            (void)of->add(read(texts.back()).rules[0], "t.dl");
        }
        auto t = circuit::MachineType::make(std::move(of));
        if (!t) FAIL(t.error().message());
        return std::move(*t);
    }
    // Some of what a rule reads of s and o it reads with the dates.
    std::string rule()
    {
        std::string is = undated();
        if (!dated) return is;
        size_t body = is.find(" :- "), n = 0;
        for (size_t at = body; at != std::string::npos && (at = is.find_first_of("so", at + 1)) != std::string::npos;) {
            if (is[at + 1] != '(' || is[at - 1] != ' ' || !(is.substr(at - 2, 2) == ", " || is.substr(at - 2, 2) == "- ") || is.find("count") < at || dice(3) == 0) continue;
            const std::string t = std::format("t{}", n++);
            const std::string more = std::array<std::string, 4>{", _, _)", ", _, \"self\")", ", " + t + ", \"world\"), now(n" + t + "), n" + t + " - " + t + " > 0", ", " + t + ", _), " + t + " % 2 = 0"}[dice(4)];
            const size_t end = is.find(')', at);
            is.replace(end, 1, more);
            is.insert(at, "dated ");
            at = end;
        }
        return is;
    }
    std::string undated()
    {
        if (traced && dice(3) == 0) return asking();
        if (budgeted && dice(10) == 0) {
            return ".phase " + PHASES[dice(phases)] + "\n" + std::format("{}sys_budget(\"d{}\", y) :- {}.", dice(3) ? "+" : "-", dice(5), dice(2) ? "e(_, y)" : "s(_, y), now(_)");
        }
        if (keyed && dice(6) == 0) {
            static const std::vector<std::string> LABELS{"\"a\"", "\"b\"", "\"c\""};
            const std::string over = ".phase " + PHASES[dice(phases)] + "\nsys_over(" + dice.of(LABELS) + ", " + dice.of(LABELS) + ")";
            return over + (dice(2) ? "." : " :- s(" + std::to_string(dice(4)) + ", _).");
        }
        if (keyed) {
            std::string is = some_rule(dice, phases, open);
            const size_t head = is.find('\n') + 1;
            static const std::vector<std::string> LABELS{"", "a: ", "b: ", "c: "};
            if (is.substr(head, 3) == "d3(" || is.substr(head, 3) == "d4(") is.insert(head, dice.of(LABELS));
            return is;
        }
        if (demand) return some_rule(dice, phases, open);
        const RandomRule r = random_rule(dice, phases);
        return ".phase " + PHASES[r.phase] + "\n" + r.text(false);
    }
    // For a step after one at `after`; the first has most.
    Given some(int64_t after, bool begins)
    {
        Given g{after + int64_t(dice(3))};
        for (size_t i = begins ? 8 : dice(3); i-- > 0;) {
            texts.push_back(rule());
            g.rules.emplace_back(texts.back(), 1);
        }
        for (size_t i = begins ? 0 : dice(3); i-- > 0;) g.rules.emplace_back(dice.of(texts), dice(4) ? -1 : 1);
        for (size_t i = (begins ? 14 : 3) + dice(6); i-- > 0;) {
            const size_t k = dice(5);
            const std::string rel = k < 2 ? demand ? "e" : dice.of(EVENTS) : k < 3 ? demand ? "s" : dice.of(STATES) : k < 4 || demand ? "i" : "t";
            if (open && dice(4) == 0) {
                g.facts.emplace_back(dice(2) ? "o" : "not o", Row{int64_t(dice(4)), int64_t(dice(4))}, dice(3) ? 1 : -1);
                continue;
            }
            g.facts.emplace_back(rel, Row{int64_t(rel == "t" ? size_t(after) : 0) + int64_t(dice(4)), int64_t(dice(4))}, dice(3) ? 1 : -1);
        }
        for (size_t i = programmed ? dice(3) : 0; i-- > 0;) program(g);
        for (size_t i = budgeted ? dice(3) : 0; i-- > 0;) {
            const std::string rel = dice(12) == 0 ? dice.of(std::vector<std::string>{"e", "nope", "by d3", "sys_fired", "i"}) : std::format("d{}", dice(5));
            g.budgets.emplace_back(rel, std::array<int64_t, 7>{0, 1, 1, 2, 2, 3, 50}[dice(7)], dice(3) ? 1 : -1);
        }
        return g;
    }
    // For a machine that begins with another's rows: a wish that is refused is told of once, and of its beginning again.
    static void no_wishes_of_budgets(Given& g)
    {
        std::erase_if(g.programs, [](const auto& p) { return std::get<1>(p).contains("sys_budget("); });
    }
    // A name's text comes, goes, or gives place to another; now and then one is there beside it, or cannot be read.
    void program(Given& g)
    {
        const std::string name(1, char('p' + dice(3)));
        std::string& last = programs[name];
        const size_t k = dice(8);
        if (!last.empty() && k > 0) g.programs.emplace_back(name, last, -1);
        if (k > 5) return;
        last.clear();
        for (size_t n = 1 + dice(3); n-- > 0;) {
            texts.push_back(rule());
            last += texts.back() + "\n";
        }
        if (k == 1) last += ".decl of_" + name + "(x: number)\n.output of_" + name + "\nof_" + name + "(x) :- s(x, _).\n";
        if (k == 2) last += dice.of(std::vector<std::string>{"d(1", "s(1, 2).", ".budget d0 2", "nobody(x) :- s(x, _).", ".decl s(x: symbol)"});
        g.programs.emplace_back(name, last, 1);
    }
};

inline void same(const std::map<std::string, Lines>& now, const std::map<std::string, Lines>& then)
{
    for (const auto& [n, l]: then) {
        INFO(n);
        // Told since some rule of its phase asked, though it was refused or taken back.
        if (n.starts_with("sys_unanswered") && l.empty()) continue;
        REQUIRE(now.at(n) == l);
    }
}

// Both say the same, and with `sizes` hold as much. `refused`: rules were, of which a record says nothing; what one asked of a phase is told from then on
// where it was refused. `less`: rules were taken back, or a supposition with them, of which a record says nothing either; what was made for them the twin
// may not have.
inline void same_now(Machine& m, Machine& twin, bool sizes, bool refused, bool less = false)
{
    // What a text declared in a step that was taken back stays too.
    REQUIRE((less ? twin.declared().rels.size() >= m.declared().rels.size() : twin.declared().rels.size() == m.declared().rels.size()));
    const auto is = told(twin, true), want = told(m, true);
    for (const auto& [n, l]: want) {
        INFO(n);
        if (refused && n.starts_with("sys_unanswered") && is.at(n).empty()) continue;
        REQUIRE(is.at(n) == l);
    }
    std::string rules;
    for (Machine* const of: {&twin, &m}) {
        for (const uint64_t n: of->numbers(0)) {
            if (const auto r = of->rule(n)) rules += std::format("{} {} {} {}\n", of == &m ? "m   " : "twin", n, r->place, r->text);
        }
    }
    INFO(rules);
    REQUIRE(twin.numbers(0) == m.numbers(0));
    for (const uint64_t n: m.numbers(0)) {
        const auto told_a = m.rule(n), told_b = twin.rule(n);
        REQUIRE((told_a && told_b));
        const auto &a = *told_a, &b = *told_b;
        REQUIRE(std::tie(b.place, b.text, b.phase, b.head, b.reads, b.times) == std::tie(a.place, a.text, a.phase, a.head, a.reads, a.times));
    }
    if (sizes) {
        const auto a = m.circuit().sizes(), b = twin.circuit().sizes();
        REQUIRE((less ? b.tokens <= a.tokens : b.tokens == a.tokens));
        REQUIRE((less ? b.facts <= a.facts : b.facts == a.facts));
    }
}
