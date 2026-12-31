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

// Why a set of rules gives a row, or does not (docs/reeve-design.md, 11.8): the rules once more
// in a circuit, over the same relations, and its search in the rules' bodies
// (docs/datalog-why-design.md).

#include "changes.hpp"
#include "trace.hpp"
#include "vm_impl.hpp"

#include <memoria/circuit/program.hpp>
#include <memoria/sql/datalog.hpp>
#include <memoria/sql/errors.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <map>

namespace memoria::sql::reeve {

namespace {

using circuit::Reason;
using flow::Word;

constexpr size_t MostText = size_t(1) << 20, MostDepth = 100;

// What a circuit says, in the module's words.
struct Teller {
    const Program& program;
    const RulesRead& read;
    const ee::Program& declared;
    flow::Symbols& symbols;
    size_t skip;                                   // reeve_args
    size_t before;                                 // the bytes of the program before the module's text
    const std::string& text;                       // the program's
    std::map<uint64_t, ee::Loc> places;            // of the rules, by the circuit's numbers
    std::vector<std::vector<size_t>> kids;
    std::vector<bool> told;
    std::string out;

    std::string cell(const ee::Attr* a, ee::Kind kind, Word w) const
    {
        if (a && !a->record.empty()) return "[..]";
        const TypeId t = a ? datalog_column(*a) : kind == ee::Kind::symbol ? TypeId::text : kind == ee::Kind::float_ ? TypeId::float8 : TypeId::int8;
        const Value v = kind == ee::Kind::symbol ? Value::of_text(TypeId::text, symbols.text(w)) : kind == ee::Kind::float_ ? Value::of_float(TypeId::float8, flow::real_of_word(w)) : Value::of_int(TypeId::int8, flow::int_of_word(w));
        auto x = from_datalog(t, v);
        if (!x) return "?";
        auto y = from_sql(*x, SqlType{t});
        return y ? brief(*y) : "?";
    }
    std::string name(size_t relation) const
    {
        const auto& n = declared.rels[relation].name;
        for (const auto& d: read.derived) if (d.rel == n) return d.name;
        return n.ends_with('_') && (n == "contains_" || n == "match_") ? n.substr(0, n.size() - 1) : n;
    }
    std::string cells(const Reason& r, size_t from, size_t to) const
    {
        std::string s;
        for (size_t i = from; i < to; i++) {
            const ee::Attr* a = r.relation ? &declared.rels[*r.relation].attrs[i] : nullptr;
            std::string open = "_";
            for (const auto& [x, y]: r.equal) if (x == i || y == i) open = "_" + std::to_string(x);   // equal ones have one name
            s += (i > from ? ", " : "") + (r.cells[i] ? cell(a, a ? a->kind : r.kinds[i], *r.cells[i]) : open);
        }
        return s;
    }
    std::string rule(uint64_t number) const
    {
        const auto it = places.find(number);
        if (it == places.end()) return "a rule";
        const size_t at = datalog_offset(text, it->second);
        const Pos pos = at < before ? 0 : read.text.place(at - before);
        const auto [line, column] = line_column(program.text, pos);
        const size_t b = program.text.rfind('\n', pos ? pos - 1 : 0), e = program.text.find('\n', pos);
        std::string_view l = std::string_view(program.text).substr(b == std::string::npos ? 0 : b + 1);
        l = l.substr(0, e == std::string::npos ? l.size() : e - (b == std::string::npos ? 0 : b + 1));
        while (!l.empty() && std::isspace(uint8_t(l[0]))) l.remove_prefix(1);
        while (!l.empty() && std::isspace(uint8_t(l.back()))) l.remove_suffix(1);
        return std::format("line {}: {}", line, l);
    }
    void tell(const circuit::Explanation& e, size_t i, size_t depth)
    {
        if (e.nodes[i].kind == Reason::again) i = e.nodes[i].same;
        const Reason& r = e.nodes[i];
        if (r.relation && *r.relation == skip) return;
        const bool above = told[i] && r.kind == Reason::derived;
        told[i] = true;
        std::string s;
        if (r.relation) s = name(*r.relation) + "(" + cells(r, 0, r.cells.size()) + ")";
        if (!r.what.empty() && !r.kinds.empty() && r.kind != Reason::fails) {
            const size_t group = r.cells.size() - 1 - r.witnesses, by = r.what == "pick";
            s = r.what + " = " + cells(r, group, r.cells.size()) + (group > by ? " for " + cells(r, 0, group - by) : "") + (by ? ", by " + cells(r, group - 1, group) : "");
        }
        switch (r.kind) {
            case Reason::given: s += "  given"; break;
            case Reason::derived: s += above ? "  as above" : "  by " + rule(r.rule); break;
            case Reason::again: break;
            case Reason::left: s += "  no rule gives it any more"; break;
            case Reason::absent: s = "no " + s; break;
            case Reason::aggregate: s += r.more ? ", of more than these:" : ""; break;
            case Reason::member: s = "of " + (r.cells.empty() ? "a match" : cells(r, 0, r.cells.size())); break;
            case Reason::deeper: s += "  not looked at further"; break;
            case Reason::missing:
                s = "no " + s;
                if (r.what == "no rules") s += "  no rule gives one";
                if (e.unfit) s += "  rules with other heads: " + std::to_string(e.unfit);
                if (r.more) s += "  more rules than these";
                break;
            case Reason::nearly: s = "by " + rule(r.rule) + (r.more ? "  LACKS more than one condition, the first:" : "  LACKS one condition:"); break;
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
        out += std::string(2 * depth, ' ') + s + "\n";
        if (above || kids[i].empty()) return;
        if (depth == MostDepth || out.size() > MostText) {
            out += std::string(2 * depth + 2, ' ') + "...\n";
            return;
        }
        for (const size_t k: kids[i]) tell(e, k, depth + 1);
    }
};

Unexpected of_circuit(const Error& e)
{
    const DatalogError d = datalog_error(e);
    return fail(d.code.empty() ? "0A000" : d.code, "rules: " + d.what, d.hint);
}

}

Expected<std::string> Run::why(const Val& relation, const Val& row)
{
    if (!relation.is(VT::relation) || !relation.as<RelationO>().rules.is(VT::ruleset)) {
        return fail("42804", std::format("the code's value is {}: one of a set of rules' relations is asked about", kind_of(relation)), "`routes(sql select a, b from road).reach`");
    }
    const auto& of = relation.as<RelationO>();
    const auto& r = of.rules.as<RulesetO>();
    const auto& read = r.program->rules[size_t(r.rules)];
    TextPool pool;
    LOGOS_TRY(const auto in, rules_input(r, pool));
    auto text = rules_program(read, in.tables, in.types, size_t(of.derived));
    if (!text) return fail("42804", "rules: " + text.error().what, text.error().hint);
    auto view = parse_datalog_view(*text);
    if (!view) return fail(view.error().code, "rules: " + view.error().what, view.error().hint);
    std::vector<std::vector<TypeId>> types;
    for (const auto& t: in.tables) {
        types.emplace_back();
        for (const auto& c: t.types) types.back().push_back(c.id);
    }
    if (!in.args.empty()) {
        types.emplace_back();
        for (const auto& c: in.types) types.back().push_back(c.id);
    }
    if (const auto e = set_table_types(*view, types)) return fail(e->code, "rules: " + e->what, e->hint);

    circuit::Program p;
    ee::Program bare = view->program;
    bare.rules.clear();
    if (auto d = p.declare(bare); !d) return of_circuit(d.error());
    const auto& declared = p.declared();
    std::map<uint64_t, ee::Loc> places;
    for (const auto& rule: view->program.rules) {
        const ee::Loc loc = rule.head.loc;
        if (auto a = p.add(rule, "rules"); !a) return of_circuit(a.error());
        // One may get the number that another of them had: all out, then all in.
        std::vector<std::pair<uint64_t, ee::Loc>> moved;
        for (const auto& [was, is]: p.renumbered()) {
            if (auto n = places.extract(was)) moved.emplace_back(is, n.mapped());
        }
        for (const auto& [is, at]: moved) places.insert_or_assign(is, at);
        places.emplace(p.last().rule, loc);
    }
    auto& c = p.circuit();
    auto word = [&](const ee::Attr& a, TypeId t, const Value& v) -> Expected<Word> {
        LOGOS_TRY(const Value x, to_datalog(t, v, pool));
        return a.kind == ee::Kind::symbol ? c.symbols().intern(x.s) : a.kind == ee::Kind::float_ ? flow::word_of_real(x.f) : flow::word_of_int(x.i);
    };
    std::vector<Word> words;
    size_t n = 0;
    auto given = [&](auto&& each) -> Expected<void> {
        const int rel = declared.find_rel(view->tables[n].rel);
        const auto& attrs = declared.rels[size_t(rel)].attrs;
        LOGOS_TRY_VOID(each([&](auto&& cell) -> Expected<void> {
            words.clear();
            for (size_t i = 0; i < attrs.size(); i++) {
                const Value& v = cell(i);
                if (v.null) return fail("22004", std::format("a null in the column `{}` of `{}`, which is given to rules", view->tables[n].columns[i].name, view->tables[n].rel));
                LOGOS_TRY(const Word w, word(attrs[i], types[n][i], v));
                words.push_back(w);
            }
            if (auto x = c.change(size_t(rel), words, 1); !x) return of_circuit(x.error());
            return poll();
        }));
        n++;
        return {};
    };
    for (const auto& a: r.args) {
        if (a.null()) continue;
        Text q;
        q.text = "select distinct * from ";
        LOGOS_TRY_VOID(relation_text(a, q, false));
        q.text += " x";
        LOGOS_TRY(const auto got, run(q, 0, true));
        const auto& it = got.as<Iter>();
        LOGOS_TRY_VOID(given([&](auto&& put) -> Expected<void> {
            for (size_t k = 0; k < it.r.rows.size(); k++) { LOGOS_TRY_VOID(put([&](size_t i) { return it.r.rows.cell(k, i); })); }
            return {};
        }));
    }
    const size_t args_at = in.args.empty() ? SIZE_MAX : size_t(declared.find_rel(view->tables[n].rel));
    if (!in.args.empty()) {
        LOGOS_TRY_VOID(given([&](auto&& put) { return put([&](size_t i) { return in.args[i].v; }); }));
    }
    if (auto s = p.step(); !s) return of_circuit(s.error());

    // The row asked for: what is not said is open.
    const auto& d = read.derived[size_t(of.derived)];
    const int rel = declared.find_rel(d.rel);
    const auto& attrs = declared.rels[size_t(rel)].attrs;
    std::vector<std::optional<Word>> cells(attrs.size());
    if (!row.null()) {
        if (!row.is(VT::doc)) return fail("42804", std::format("a row is a document of columns, and this is {}", kind_of(row)), "`{\"a\": \"x\"}`; a column left out may be anything");
        const auto& given = row.as<DocO>();
        for (size_t i = 0; i < given.v.size(); i++) {
            const auto& name = given.shape->names[i];
            const auto it = std::ranges::find(d.columns, name);
            if (it == d.columns.end()) {
                std::string has;
                for (const auto& x: d.columns) has += (has.empty() ? "" : ", ") + x;
                return fail("42703", std::format("`{}` has no column `{}`", d.name, name), "it has " + has);
            }
            const auto& a = attrs[size_t(it - d.columns.begin())];
            const TypeId t = datalog_column(a);
            LOGOS_TRY(auto x, to_sql(given.v[i], pool));
            if (x.v.null) return fail("22004", std::format("`{}` is null, and rules know no null", name), "leave the column out if it may be anything");
            if (x.v.type != t) { LOGOS_TRY(x.v, cast(x.v, SqlType{t}, pool, true)); }
            LOGOS_TRY(cells[size_t(it - d.columns.begin())], word(a, t, x.v));
        }
    }
    auto e = c.why_not(size_t(rel), cells);
    if (!e) return of_circuit(e.error());
    Teller t{*r.program, read, declared, c.symbols(), args_at, text->size() - read.text.text.size(), *text, std::move(places), std::vector<std::vector<size_t>>(e->nodes.size()), std::vector<bool>(e->nodes.size()), {}};
    for (size_t i = 1; i < e->nodes.size(); i++) t.kids[e->nodes[i].parent].push_back(i);
    t.tell(*e, 0, 0);
    return std::move(t.out);
}

}
