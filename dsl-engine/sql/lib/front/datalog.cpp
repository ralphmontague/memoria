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


#include <memoria/sql/datalog.hpp>
#include <memoria/ee/analysis.hpp>
#include <memoria/sql/datalog_names.hpp>

#include "datalog_parser.hpp"
#include "../ir/datalog_ir.hpp"
#include "../ir/tom_read.hpp"

#include <algorithm>
#include <charconv>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <ranges>
#include <set>

namespace memoria::sql {

std::string DatalogLibrary::lacks(std::string_view name) const
{
    std::string has;
    for (const auto& n: names) has += (has.empty() ? "" : ", ") + n;
    return std::format("the library has no text '{}'; it has {}", name, has.empty() ? "none" : has);
}

using namespace memoria::ee;

std::string unquote(std::string_view s)
{
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        s = s.substr(1, s.size() - 2);
    }
    std::string r;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            const char c = s[++i];
            switch (c) {
                case 'n': r += '\n'; break;
                case 't': r += '\t'; break;
                case 'r': r += '\r'; break;
                default:  r += c; break;
            }
        }
        else {
            r += s[i];
        }
    }
    return r;
}

ExprPtr clone(const ExprPtr& e)
{
    if (!e) {
        return e;
    }
    auto c = std::make_shared<Expr>(*e);
    for (auto& a: c->args) {
        a = clone(a);
    }
    for (auto& l: c->body) {
        l = clone(l);
    }
    return c;
}

Atom clone(const Atom& a)
{
    Atom c = a;
    for (auto& e: c.args) {
        e = clone(e);
    }
    return c;
}

Literal clone(const Literal& l)
{
    Literal c = l;
    c.atom = clone(l.atom);
    c.cond = clone(l.cond);
    return c;
}

Dnf dnf_and(const Dnf& a, const Dnf& b)
{
    Dnf r;
    for (const auto& x: a) {
        for (const auto& y: b) {
            Alternative both;
            for (const auto* of: {&x, &y}) {
                for (const auto& l: of->body) {
                    both.body.push_back(clone(l));
                }
                both.text += (both.text.empty() || of->text.empty() ? "" : ", ") + of->text;
            }
            r.push_back(std::move(both));
        }
    }
    return r;
}

size_t ProgramText::origin(size_t off) const noexcept
{
    if (pieces.empty()) return off;
    auto it = std::ranges::upper_bound(pieces, off, {}, &Piece::at);
    const Piece& p = *std::prev(it);   // the first is at 0
    return p.macro ? p.from : p.from + (off - p.at);
}

ProgramSource::ProgramSource(std::string_view s, const ProgramText& t, Loc at): source(s), text(&t), begins(at), line_starts{0}
{
    for (size_t i = 0; i < source.size(); i++) {
        if (source[i] == '\n') {
            line_starts.push_back(i + 1);
        }
    }
}

DatalogState::DatalogState(std::string_view source, const ProgramText& text, std::string file): source_(source, text), now_(&source_)
{
    program.file = std::move(file);
}

std::string DatalogState::source(size_t off, size_t length) const
{
    const std::string_view t = now_->text->text;
    if (length > t.size() || off > t.size() - length) return {};
    std::string r(t.substr(off, length));
    std::ranges::replace(r, ProgramText::NameDot, '.');
    return r;
}

Loc DatalogState::loc(size_t off) const noexcept
{
    if (off > now_->text->text.size()) {
        return {};
    }
    off = now_->text->origin(off);
    const auto& starts = now_->line_starts;
    const size_t line = size_t(std::ranges::upper_bound(starts, off) - starts.begin());
    const Loc from = now_->begins;
    return Loc{uint32_t(line) + from.line - 1, uint32_t(off - starts[line - 1]) + (line == 1 ? from.column : 1), from.text};
}

bool DatalogState::add_decl(std::string_view name, Loc at, std::vector<Attr> attrs, const std::vector<Qualifier>& qualifiers)
{
    RelDecl d;
    d.name = std::string(name);
    d.attrs = std::move(attrs);
    d.loc = at;
    static const std::set<std::string_view> ignored{"btree", "brie", "btree_delete", "magic", "no_magic",
                                                    "inline", "no_inline", "overridable"};
    // `key a, b`: the word, a column, and those after commas.
    enum { none, first, next } in_key{};
    bool names_best{};              // `least d`: the word was the last thing
    for (const auto& [q, q_loc, keys, comma]: qualifiers) {
        if (names_best) {
            names_best = false;
            const auto it = std::ranges::find(d.attrs, q, &Attr::name);
            const char* const word = d.best < 0 ? "least" : "greatest";
            if (it == d.attrs.end()) {
                add_error(q_loc, std::format("{}: relation '{}' has no attribute {}", word, name, q));
            }
            else if (it + 1 != d.attrs.end()) {
                add_error(q_loc, std::format("{}: attribute {} of relation '{}' has to be the last one", word, q, name));
            }
            continue;
        }
        if (in_key == first ? !comma : comma) {
            const auto it = std::ranges::find(d.attrs, q, &Attr::name);
            if (in_key == none) {
                add_error(q_loc, std::format("syntax error near ', {}': what follows a declaration is separated by spaces", q));
            }
            else if (it == d.attrs.end()) {
                add_error(q_loc, std::format("key: relation '{}' has no attribute {}", name, q));
            }
            else if (std::ranges::find(d.key, int(it - d.attrs.begin())) != d.key.end()) {
                add_error(q_loc, std::format("key: attribute {} is in it twice", q));
            }
            else {
                d.key.push_back(int(it - d.attrs.begin()));
            }
            in_key = in_key == first ? next : in_key;
            continue;
        }
        in_key = none;
        if (q == "key") {
            if (!d.key.empty()) {
                add_error(q_loc, std::format("relation '{}' has a key already", name));
            }
            in_key = first;
        }
        else if (q == "choice-domain") {
            for (const auto& k: keys) {
                auto& key = d.choice.emplace_back();
                for (const auto& a: k) {
                    auto it = std::ranges::find(d.attrs, a, &Attr::name);
                    if (it == d.attrs.end()) {
                        add_error(q_loc, std::format("choice-domain: relation '{}' has no attribute {}", name, a));
                        continue;
                    }
                    key.push_back(int(it - d.attrs.begin()));
                }
            }
            if (d.choice.size() == 1 && d.choice[0].size() == d.attrs.size()) {
                add_error(q_loc, "choice-domain: a key of every attribute chooses nothing");
            }
        }
        else if (q == "input") {
            d.input = true;
        }
        else if (q == "output") {
            d.output = true;
        }
        else if (q == "printsize") {
            d.printsize = true;
        }
        else if (q == "demand") {
            d.demand = true;
        }
        else if (q == "event" || q == "state" || q == "timer" || q == "action") {
            const RelKind is = q == "event" ? RelKind::event : q == "state" ? RelKind::state : q == "timer" ? RelKind::timer : RelKind::action;
            if (d.is != RelKind::plain && d.is != is) {
                add_error(q_loc, std::format("relation '{}' is of two kinds: event, state, timer and action exclude each other", name));
            }
            d.is = is;
        }
        else if (q == "open") {
            d.open = true;
        }
        else if (q == "said") {
            d.said = true;
        }
        else if (q == "dated") {
            d.dated = true;
        }
        else if (q == "circular") {
            d.circular = true;
        }
        else if (q == "least" || q == "greatest") {
            if (d.best) {
                add_error(q_loc, std::format("relation '{}' keeps the {} already", name, d.best < 0 ? "least" : "greatest"));
            }
            d.best = q == "least" ? -1 : 1;
            names_best = true;
        }
        else if (q == "eqrel") {
            eqrels_.emplace_back(d.name, q_loc);
        }
        else if (!ignored.contains(q)) {
            add_error(q_loc, std::format("relation qualifier '{}' is not supported", q));
        }
    }
    if (names_best) {
        add_error(d.loc, std::format("relation '{0}': `{1}` names a column, `{1} d`", name, d.best < 0 ? "least" : "greatest"));
    }
    if (in_key == first) {
        add_error(d.loc, std::format("relation '{}': a key names columns, `key a, b`", name));
    }
    if (!d.key.empty() && d.key.size() == d.attrs.size()) {
        add_error(d.loc, std::format("relation '{}': a key of every column leaves nothing in which two rows could exclude each other", name));
    }
    if (d.said && d.is != RelKind::event) {
        add_error(d.loc, std::format("relation '{}' is said: only an event can be, `event said`", name));
    }
    if (d.open && d.is != RelKind::state) {
        add_error(d.loc, std::format("relation '{}' is open: only a state can be, `state open`", name));
    }
    if (d.dated && d.is != RelKind::state) {
        add_error(d.loc, std::format("relation '{}' is dated: only a state can be, `state dated`", name));
    }
    if (program.find_rel(d.name) >= 0) {
        add_error(d.loc, std::format("relation '{}' is declared twice", name));
    }
    std::optional<RelDecl> dates;
    if (d.dated) {
        dates = ee::dates_of(d);
    }
    program.add_rel(std::move(d));
    if (dates) {
        program.add_rel(std::move(*dates));
    }
    return true;
}

void DatalogState::new_type(std::string_view name, Loc at)
{
    if (name == Program::FACT) {
        add_error(at, "the type 'fact' is there already: a row of any relation as a value, `fact r(..)`");
    }
    if (types_.contains(name) || records_.contains(name) || adts_.contains(name)) {
        add_error(at, std::format("type '{}' is declared twice", name));
    }
}

bool DatalogState::add_type(std::string_view name, Loc at, const std::vector<std::string>& parts)
{
    new_type(name, at);
    types_[std::string(name)] = {parts, at};
    return true;
}

bool DatalogState::add_adt(std::string_view name, Loc at, std::vector<std::pair<std::string, std::vector<Attr>>> branches)
{
    new_type(name, at);
    adts_[std::string(name)] = {std::move(branches), at};
    return true;
}

bool DatalogState::add_record_type(std::string_view name, Loc at, std::vector<Attr> fields)
{
    new_type(name, at);
    records_[std::string(name)] = {std::move(fields), at};
    return true;
}

bool DatalogState::add_io(std::string_view directive, std::vector<IoTarget>& targets)
{
    for (auto& t: targets) {
        ios_.push_back(Io{std::string(directive), std::move(t.name), std::move(t.params), t.loc});
    }
    return true;
}

bool DatalogState::add_clause(std::vector<Atom> heads, Dnf body)
{
    for (const auto& conj: body) {
        for (const auto& h: heads) {
            Rule r;
            r.head = clone(h);
            r.loc = h.loc;
            for (const auto& l: conj.body) {
                r.body.push_back(clone(l));
            }
            program.rules.push_back(std::move(r));
        }
    }
    return true;
}

ExprPtr DatalogState::functor(std::string_view name, Loc at, std::vector<ExprPtr> args)
{
    auto e = std::make_shared<Expr>();
    e->op = ExprOp::functor;
    e->name = std::string(name);
    e->loc = at;
    if (e->loc.line == 0 && !args.empty() && args[0]) {
        e->loc = args[0]->loc;
    }
    e->args = std::move(args);
    return e;
}

ExprPtr DatalogState::variable(std::string_view name, Loc at)
{
    auto e = std::make_shared<Expr>();
    e->op = name == "_" ? ExprOp::unnamed : ExprOp::var;
    e->name = std::string(name);
    e->loc = at;
    return e;
}

ExprPtr DatalogState::constant(std::string_view text, ConstForm form, Loc at)
{
    auto e = std::make_shared<Expr>();
    e->op = ExprOp::constant;
    e->loc = at;
    switch (form) {
        case ConstForm::string:
            e->text = unquote(text);
            e->literal_string = true;
            break;
        case ConstForm::unsigned_:
            e->text = std::string(text.substr(0, text.size() - 1));
            e->literal_unsigned = true;
            break;
        case ConstForm::float_:
            e->text = std::string(text);
            e->literal_float = true;
            break;
        case ConstForm::integer:
            e->text = std::string(text);
            break;
    }
    return e;
}

ExprPtr DatalogState::record(Loc at, std::vector<ExprPtr> fields)
{
    auto e = std::make_shared<Expr>();
    e->op = ExprOp::record;
    e->loc = at;
    e->args = std::move(fields);
    return e;
}

ExprPtr DatalogState::fact(std::string_view relation, bool denied, Loc at, std::vector<ExprPtr> args)
{
    auto e = std::make_shared<Expr>();
    e->op = ExprOp::record;
    e->name = Program::fact_type((denied ? "!" : "") + std::string(relation));
    e->args = std::move(args);
    e->loc = at;
    return e;
}

ExprPtr DatalogState::constructor(std::string_view branch, Loc at, std::vector<ExprPtr> args)
{
    auto e = std::make_shared<Expr>();
    e->op = ExprOp::record;
    e->name = "$" + std::string(branch);
    e->loc = at;
    e->args = std::move(args);
    return e;
}

ExprPtr DatalogState::nil(Loc at)
{
    auto e = std::make_shared<Expr>();
    e->op = ExprOp::record;
    e->name = "nil";
    e->loc = at;
    return e;
}

ExprPtr DatalogState::negate(Loc minus, ExprPtr e)
{
    if (e->op == ExprOp::constant && !e->literal_string && !e->literal_unsigned && e->text[0] != '-') {
        e->text = "-" + e->text;
        e->loc = minus;
        return e;
    }
    return functor("neg", {}, {std::move(e)});
}

ExprPtr DatalogState::aggregate(std::string_view fn, Loc at, ExprPtr target, std::vector<Literal> body, std::vector<ExprPtr> by)
{
    auto e = std::make_shared<Expr>();
    e->op = ExprOp::aggregate;
    e->name = std::string(fn);
    e->loc = at;
    if (target) {
        e->args.push_back(std::move(target));
    }
    std::ranges::move(by, std::back_inserter(e->args));
    e->body = std::move(body);
    return e;
}

std::optional<DatalogError> DatalogState::finish()
{
    // A type's kind: a base, or the common kind of its parts. Each is asked once: its parts may have parts in common.
    constexpr int MaxTypes = 1000;              // that stand for one another
    std::map<std::string, std::pair<bool, std::optional<Kind>>, std::less<>> kinds;     // and whether it is known
    std::function<std::optional<Kind>(const std::string&, Loc, int)> kind_of =
        [&](const std::string& name, Loc at, int depth) -> std::optional<Kind> {
        if (name == "number") return Kind::number;
        if (name == "unsigned") return Kind::unsigned_;
        if (name == "float") return Kind::float_;
        if (name == "symbol") return Kind::symbol;
        if (name == Program::FACT || records_.contains(name) || adts_.contains(name)) return Kind::number;   // a record's reference, an ADT's
        auto it = types_.find(name);
        if (it == types_.end() && known) {
            if (known->records.contains(name) || known->adts.contains(name)) return Kind::number;
            if (const auto k = known->types.find(name); k != known->types.end()) return k->second.kind;
        }
        if (it == types_.end() && sql_types) {
            if (const auto k = datalog_domain_kind(name)) return k;
        }
        if (it == types_.end() && name == Program::PATH) {
            return Kind::unsigned_;
        }
        if (it == types_.end() && name == Program::INSTANT) {
            return Kind::number;
        }
        if (it == types_.end()) {
            add_error(at, std::format("type '{}' is not declared", name));
            return std::nullopt;
        }
        const auto [was, fresh] = kinds.try_emplace(name);
        if (!fresh) {
            if (!was->second.first) {
                add_error(it->second.second, std::format("type '{}' is defined by itself", name));
            }
            return was->second.second;
        }
        if (depth > MaxTypes) {
            add_error(it->second.second, std::format("type '{}' is the last of more than {} types that are each defined by the next", name, MaxTypes));
            return std::nullopt;
        }
        std::optional<Kind> k;
        for (const auto& p: it->second.first) {
            auto pk = kind_of(p, it->second.second, depth + 1);
            if (!pk) {
                return std::nullopt;
            }
            if (k && *k != *pk) {
                add_error(it->second.second,
                    std::format("union type '{}' mixes {} and {}", name, to_string(*k), to_string(*pk)));
                return std::nullopt;
            }
            k = pk;
        }
        was->second = {true, k};
        return k;
    };

    // Every declared type resolves, used or not.
    for (const auto& [name, def]: types_) {
        kind_of(name, def.second, 0);
    }
    // A type's record type: itself, or the one it names (`.type A = R`, `<: R`).
    std::function<std::string(const std::string&, int)> record_of = [&](const std::string& name, int depth) -> std::string {
        if (name == Program::FACT || records_.contains(name) || adts_.contains(name)) return name;
        auto it = types_.find(name);
        if (it == types_.end() && known) {
            if (known->records.contains(name) || known->adts.contains(name)) return name;
            if (const auto k = known->types.find(name); k != known->types.end()) return k->second.record;
        }
        if (it == types_.end() || it->second.first.size() != 1 || depth > MaxTypes) return {};
        return record_of(it->second.first[0], depth + 1);
    };
    // SQL's type that a type is or stands for. A union has parts of one.
    std::map<std::string, std::string, std::less<>> domains;
    std::function<std::string(const std::string&, int)> domain_of = [&](const std::string& name, int depth) -> std::string {
        if (!sql_types || name == Program::FACT || records_.contains(name) || adts_.contains(name) || depth > MaxTypes) return {};
        auto it = types_.find(name);
        if (it == types_.end() && known) {
            if (const auto k = known->types.find(name); k != known->types.end()) return k->second.domain;
        }
        if (it == types_.end()) return datalog_domain_kind(name) ? name : std::string();
        const auto [was, fresh] = domains.try_emplace(name);
        if (!fresh) return was->second;
        std::optional<std::string> r;
        for (const auto& part: it->second.first) {
            std::string d = domain_of(part, depth + 1);
            if (r && *r != d) {
                const auto called = [](const std::string& x) { return x.empty() ? std::string("a type of Datalog's own") : x; };
                add_error(it->second.second, std::format("union type '{}' mixes {} and {}", name, called(*r), called(d)));
                return {};
            }
            r = std::move(d);
        }
        return was->second = r.value_or("");
    };
    for (const auto& [name, def]: types_) {
        domain_of(name, 0);
        // A value of it would not tell which of them it is, and they are numbers all.
        for (const auto& part: def.first) {
            if (def.first.size() > 1 && !record_of(part, 0).empty()) {
                add_error(def.second, std::format("union type '{}' has the record type '{}' in it; a type with branches is one of records: .type {} = A {{..}} | B {{..}}", name, part, name));
                break;
            }
        }
    }
    const auto no_domain = [&](const Attr& f, Loc at) {
        if (const std::string d = domain_of(f.type_name, 0); !d.empty()) {
            add_error(at, std::format("field '{}' of a record is a {}, and a record can have numbers, floats, symbols and records only", f.name, d));
        }
    };
    for (auto& [name, def]: records_) {
        auto fields = def.first;
        for (auto& f: fields) {
            no_domain(f, def.second);
            if (auto k = kind_of(f.type_name, def.second, 0)) f.kind = *k;
            f.record = record_of(f.type_name, 0);
        }
        program.records[name] = std::move(fields);
    }
    // An ADT's branch B: the record type $B, its tag first (V7.3).
    std::map<std::string, std::string> branch_of;
    for (auto& [name, def]: adts_) {
        std::vector<std::string> names;
        for (auto& [b, fs]: def.first) {
            if (!branch_of.emplace(b, name).second) {
                add_error(def.second, std::format("branch '{}' is declared twice", b));
            }
            names.push_back(b);
        }
        std::ranges::sort(names);
        for (auto& [b, fs]: def.first) {
            std::vector<Attr> fields(1);
            fields[0].name = "$tag";
            fields[0].type_name = "number";
            for (auto f: fs) {
                no_domain(f, def.second);
                if (auto k = kind_of(f.type_name, def.second, 0)) f.kind = *k;
                f.record = record_of(f.type_name, 0);
                fields.push_back(std::move(f));
            }
            program.records["$" + b] = std::move(fields);
        }
        program.adts[name] = std::move(names);
    }
    for (const auto& [name, def]: types_) {
        Attr a;
        if (auto k = kind_of(name, def.second, 0)) a.kind = *k;
        a.type_name = def.first.size() == 1 ? def.first[0] : std::string();
        a.record = record_of(name, 0);
        a.domain = domain_of(name, 0);
        program.types[name] = std::move(a);
    }
    for (const Given& g: given) {
        const Program* p = &program;
        int id = p->find_rel(g.rel);
        if (id < 0 && known) id = (p = known)->find_rel(g.rel);
        if (id < 0) {
            add_error(g.at, std::format("component '{}' is given '{}' as its relation '{}', and there is no such relation", g.component, g.rel, g.name));
            continue;
        }
        const auto& has = p->rels[size_t(id)].attrs;
        std::string takes = g.name + "(";
        for (const Attr& a: g.attrs) takes += (takes.back() == '(' ? "" : ", ") + a.name + ": " + a.type_name;
        takes += ")";
        if (has.size() != g.attrs.size()) {
            add_error(g.at, std::format("component '{}' takes {}, and '{}' has {} {}", g.component, takes, g.rel, has.size(), has.size() == 1 ? "column" : "columns"));
            continue;
        }
        for (size_t i = 0; i < has.size(); i++) {
            const Attr& a = g.attrs[i];
            const auto wants = kind_of(a.type_name, g.at, 0);
            const auto is = p == &program ? kind_of(has[i].type_name, p->rels[size_t(id)].loc, 0) : std::optional(has[i].kind);
            if (!wants || !is) continue;
            const std::string record = p == &program ? record_of(has[i].type_name, 0) : has[i].record;
            const std::string domain = p == &program ? domain_of(has[i].type_name, 0) : has[i].domain;
            if (*wants != *is || record_of(a.type_name, 0) != record || domain_of(a.type_name, 0) != domain) {
                add_error(g.at, std::format("component '{}' takes {}, and the column '{}' of '{}' is a {}", g.component, takes, has[i].name, g.rel, has[i].type_name));
            }
        }
    }
    for (size_t i = 0; i < program.rels.size(); i++) {
        RelDecl& r = program.rels.change(i);
        for (auto& a: r.attrs) {
            if (auto k = kind_of(a.type_name, r.loc, 0)) {
                a.kind = *k;
            }
            a.record = record_of(a.type_name, 0);
            a.domain = domain_of(a.type_name, 0);
        }
        if (r.best && !r.attrs.empty() && r.attrs.back().kind != Kind::number) {
            add_error(r.loc, std::format("{}: attribute {} of relation '{}' has to be a number", r.best < 0 ? "least" : "greatest", r.attrs.back().name, r.name));
        }
    }
    for (auto& io: ios_) {
        const int id = program.find_rel(io.name);
        if (id < 0 && open && io.directive == ".output" && std::ranges::contains(program.rules, io.name, [](const Rule& r) { return r.head.rel; })) {
            if (io.params.empty()) {
                open->outputs.emplace_back(io.name, io.loc);
                continue;
            }
        }
        if (id < 0) {
            add_error(io.loc, std::format("{} of '{}', which is not declared", io.directive, io.name));
            continue;
        }
        auto& rel = program.rels.change(size_t(id));
        auto& params = io.directive == ".input" ? rel.input_params : rel.output_params;
        for (auto& [k, v]: io.params) {
            params[k] = v;
        }
        rel.io = io.loc;
        if (io.directive == ".input") {
            rel.input = true;
        }
        else if (io.directive == ".output") {
            rel.output = true;
        }
        else {
            rel.printsize = true;
        }
    }
    // An equivalence relation (V7.4): its pairs' reflexive, symmetric and
    // transitive closure, by the closure's rules over the relation itself.
    for (const auto& [name, at]: eqrels_) {
        const int id = program.find_rel(name);
        const auto& attrs = program.rels[size_t(id)].attrs;
        if (attrs.size() != 2 || attrs[0].kind != attrs[1].kind || attrs[0].record != attrs[1].record) {
            add_error(at, std::format("an eqrel relation has two attributes of one type; '{}' has not", name));
            continue;
        }
        auto var = [&](const char* v) {
            auto e = std::make_shared<Expr>();
            e->op = ExprOp::var;
            e->name = v;
            e->loc = at;
            return e;
        };
        auto atom = [&](const char* a, const char* b) {
            Atom x;
            x.rel = name;
            x.loc = at;
            x.args = {var(a), var(b)};
            return x;
        };
        auto lit = [&](const char* a, const char* b) {
            Literal l;
            l.kind = LitKind::atom;
            l.atom = atom(a, b);
            return l;
        };
        const auto first = std::ranges::find_if(program.rules, [&](const Rule& r) { return r.head.rel == name; });
        const std::string phase = first == program.rules.end() ? std::string() : first->phase;
        auto rule = [&](Atom head, std::vector<Literal> body) {
            Rule r;
            r.head = std::move(head);
            r.body = std::move(body);
            r.loc = at;
            r.phase = phase;
            program.rules.push_back(std::move(r));
        };
        rule(atom("x", "x"), {lit("x", "y")});
        rule(atom("y", "x"), {lit("x", "y")});
        rule(atom("x", "z"), {lit("x", "y"), lit("y", "z")});
    }
    if (errors_.empty()) {
        // A relation that is neither declared nor known stays as it is written: who knows its columns places them, and the analysis says of any
        // other that it is not declared.
        auto bad = place_names(program.rules, [&](std::string_view rel) -> const std::vector<Attr>* {
            const Program* p = &program;
            int id = p->find_rel(rel);
            if (id < 0 && known) id = (p = known)->find_rel(rel);
            return id < 0 ? nullptr : &p->rels[size_t(id)].attrs;
        });
        if (bad) add_error(bad->loc, std::move(bad->what), std::move(bad->code), std::move(bad->hint));
    }
    if (errors_.empty()) {
        // The records' places are looked at with all types there are.
        std::vector<std::string> lent[2];
        for (const auto& [name, fields]: known ? known->records : program.records) {
            if (known && program.records.emplace(name, fields)) lent[0].push_back(name);
        }
        for (const auto& [name, branches]: known ? known->adts : program.adts) {
            if (known && program.adts.emplace(name, branches)) lent[1].push_back(name);
        }
        lower_records();
        for (const auto& name: lent[0]) program.records.erase(name);
        for (const auto& name: lent[1]) program.adts.erase(name);
    }
    if (!errors_.empty()) {
        return errors_.front();
    }
    return std::nullopt;
}

// ---- arguments by their columns' names (docs/query-core-design.md, 2)

size_t column_of(std::string_view name, size_t n, const std::function<std::string_view(size_t)>& column)
{
    for (size_t i = 0; i < n; i++) if (column(i) == name) return i;
    std::string small(name);
    for (char& c: small) c = char(std::tolower(uint8_t(c)));
    for (size_t i = 0; i < n; i++) if (column(i) == small) return i;
    return n;
}

std::optional<DatalogError> place_args(Atom& a, std::span<const Attr> columns, bool head)
{
    if (a.names.empty()) return std::nullopt;
    const auto refused = [&](Loc at, std::string what, std::string hint = {}) { return DatalogError{at, std::move(what), "42703", std::move(hint)}; };
    std::vector<ExprPtr> args(columns.size());
    for (size_t i = 0; i < a.names.size(); i++) {
        const Loc at = a.args[i] && a.args[i]->loc.line ? a.args[i]->loc : a.loc;
        const auto c = columns.begin() + std::ptrdiff_t(column_of(a.names[i], columns.size(), [&](size_t k) -> std::string_view { return columns[k].name; }));
        if (c == columns.end()) {
            std::string has;
            for (const Attr& x: columns) has += (has.empty() ? "" : ", ") + x.name;
            return refused(at, std::format("relation '{}' has no column '{}'", a.rel, a.names[i]), "Its columns are " + has + ".");
        }
        auto& to = args[size_t(c - columns.begin())];
        if (to) return refused(at, std::format("column '{}' of '{}' is given twice", a.names[i], a.rel), "Two conditions on a column are written after the atom: x = y.");
        to = std::move(a.args[i]);
    }
    for (size_t i = 0; i < args.size(); i++) {
        if (args[i]) continue;
        if (head) return refused(a.loc, std::format("column '{}' of '{}' has no value in the rule's head", columns[i].name, a.rel));
        args[i] = std::make_shared<Expr>();
        args[i]->op = ExprOp::unnamed;
        args[i]->loc = a.loc;
    }
    a.args = std::move(args);
    a.names.clear();
    return std::nullopt;
}

std::optional<DatalogError> place_names(std::vector<Rule>& rules, const ColumnsOf& columns)
{
    std::optional<DatalogError> bad;
    std::function<void(std::vector<Literal>&)> body;
    const auto atom = [&](Atom& a, bool head) {
        if (bad || a.names.empty()) return;
        if (const std::vector<Attr>* c = columns(a.rel)) bad = place_args(a, *c, head);
    };
    std::function<void(const ExprPtr&)> expr = [&](const ExprPtr& e) {
        if (!e) return;
        for (const auto& x: e->args) expr(x);
        body(e->body);
    };
    body = [&](std::vector<Literal>& ls) {
        for (Literal& l: ls) {
            expr(l.cond);
            atom(l.atom, false);
            for (const auto& x: l.atom.args) expr(x);
        }
    };
    for (Rule& r: rules) {
        atom(r.head, true);
        for (const auto& x: r.head.args) expr(x);
        body(r.body);
    }
    return bad;
}

// ---- records (docs/sql-engine-design.md, 5.2.1, V7.2)
//
// A record is a number, its reference (0 nil). The rules' records become
// functors: `@pack(f, ...)` makes (interns) one, `@rf(r, i)` reads its field i
// (text: the field's kind) and fails on nil. A record in a positive atom is a
// fresh variable whose fields the body then reads; in a head, a negation or an
// expression, a pack. `v = [...]` reads v's fields when v is bound by the rest of
// the body, else packs them.

namespace {

void record_vars(const ExprPtr& e, std::set<std::string>& out)
{
    if (!e) return;
    if (e->op == ExprOp::var) out.insert(e->name);
    if (e->op == ExprOp::aggregate) return;   // its own variables
    for (const auto& a: e->args) record_vars(a, out);
}

bool is_record(const ExprPtr& e) { return e && e->op == ExprOp::record; }

// A record pattern with `_` among its fields (nested ones too): it can only be
// read, never made (Q-R28: `p(x), x = [_, 1]` was "'_' in a record that is made").
bool has_unnamed(const ExprPtr& e)
{
    if (!e) return false;
    if (e->op == ExprOp::unnamed) return true;
    if (!is_record(e)) return false;
    return std::ranges::any_of(e->args, has_unnamed);
}

}

void DatalogState::lower_records()
{
    auto& recs = program.records;
    int fresh = 0;

    // An atom's attribute, where its relation is declared and has so many.
    auto attr_of = [&](const Atom& a, size_t i) -> const Attr* {
        const ee::Program* p = &program;
        int id = p->find_rel(a.rel);
        if (id < 0 && known) id = (p = known)->find_rel(a.rel);
        return id < 0 || i >= p->rels[size_t(id)].attrs.size() ? nullptr : &p->rels[size_t(id)].attrs[i];
    };
    auto attr_record = [&](const Atom& a, size_t i) -> std::string {
        const Attr* const is = attr_of(a, i);
        return is ? is->record : std::string();
    };
    auto make_var = [&](std::string name, Loc at) {
        auto v = std::make_shared<Expr>();
        v->op = ExprOp::var;
        v->name = std::move(name);
        v->loc = at;
        return v;
    };
    auto make_fn = [&](std::string name, Loc at, std::vector<ExprPtr> args, std::string text = {}) {
        auto f = std::make_shared<Expr>();
        f->op = ExprOp::functor;
        f->name = std::move(name);
        f->text = std::move(text);
        f->loc = at;
        f->args = std::move(args);
        return f;
    };
    auto make_num = [&](int64_t n, Loc at) {
        auto c = std::make_shared<Expr>();
        c->op = ExprOp::constant;
        c->text = std::to_string(n);
        c->loc = at;
        return c;
    };
    auto constraint = [&](ExprPtr cond) {
        Literal l;
        l.kind = LitKind::constraint;
        l.cond = std::move(cond);
        return l;
    };
    // The fields of a record type, or null after an error.
    auto fields_of = [&](const std::string& rtype, const ExprPtr& rec) -> const std::vector<Attr>* {
        auto it = recs.find(rtype);
        if (it == recs.end() && rtype == Program::FACT) {
            add_error(rec->loc, "a record where a fact is wanted: `fact r(..)`");
            return nullptr;
        }
        if (it == recs.end()) {
            add_error(rec->loc, "a record where the type is not a record type");
            return nullptr;
        }
        if (it->second.size() != rec->args.size()) {
            add_error(rec->loc, std::format("record type '{}' has {} fields, not {}", rtype,
                                                             it->second.size(), rec->args.size()));
            return nullptr;
        }
        return &it->second;
    };

    std::function<ExprPtr(const ExprPtr&)> lower_expr;
    std::function<void(std::vector<Literal>&)> lower_body;

    // An ADT's constructor `$B(...)` (V7.3) as the record `[tag, ...]` of type $B,
    // or an enumeration's tag; {null, ""} after an error.
    std::map<std::string, std::pair<std::string, int64_t>, std::less<>> branches;   // B: its ADT, its tag
    for (const auto& [adt, names]: program.adts) {
        for (size_t i = 0; i < names.size(); i++) branches[names[i]] = {adt, int64_t(i)};
    }
    // `fact r(..)` as the record `["r", ..]` of the type `fact r`.
    std::vector<std::string> facts;             // their types, for this text only: a machine makes its own
    auto fact = [&](const ExprPtr& rec, const std::string& given) -> std::pair<ExprPtr, std::string> {
        const std::string name = rec->name.substr(Program::FACT.size() + 1), relation = name.starts_with('!') ? name.substr(1) : name;
        const auto refused = [&](std::string what) {
            add_error(rec->loc, std::move(what));
            return std::pair{ExprPtr{}, std::string()};
        };
        if (!given.empty() && given != Program::FACT) {
            return refused(std::format("a fact, where a value of the type '{}' is wanted", given));
        }
        const ee::Program* p = &program;
        int id = p->find_rel(relation);
        if (id < 0 && known) id = (p = known)->find_rel(relation);
        if (id < 0) {
            return refused(std::format("fact {}(..): relation '{}' is not declared", name, relation));
        }
        const RelDecl& r = p->rels[size_t(id)];
        if (name != relation && !r.open) {
            return refused(std::format("fact {}(..): only of an open state it is known that a row is not so, and '{}' is none", name, relation));
        }
        if (r.attrs.size() != rec->args.size()) {
            return refused(std::format("fact {}(..): '{}' has {} {}, given {}", name, relation, r.attrs.size(), r.attrs.size() == 1 ? "column" : "columns", rec->args.size()));
        }
        if (recs.emplace(rec->name, Program::fact_fields(r))) facts.push_back(rec->name);
        auto tag = std::make_shared<Expr>();
        tag->op = ExprOp::constant;
        tag->literal_string = true;
        tag->text = name;
        tag->loc = rec->loc;
        auto e = std::make_shared<Expr>();
        e->op = ExprOp::record;
        e->loc = rec->loc;
        e->args.push_back(std::move(tag));
        e->args.insert(e->args.end(), rec->args.begin(), rec->args.end());
        return {e, rec->name};
    };
    auto constructor = [&](const ExprPtr& rec, const std::string& given) -> std::pair<ExprPtr, std::string> {
        if (Program::is_fact_type(rec->name)) return fact(rec, given);
        auto it = branches.find(std::string_view(rec->name).substr(1));
        if (it == branches.end()) {
            add_error(rec->loc, std::format("constructor '{}' is not declared", rec->name));
            return {nullptr, {}};
        }
        const auto& [adt, tag] = it->second;
        if (!given.empty() && given != adt) {
            add_error(rec->loc, std::format("'{}' is a branch of '{}', not of '{}'", rec->name, adt, given));
            return {nullptr, {}};
        }
        if (program.is_enum(adt)) {
            if (!rec->args.empty()) {
                add_error(rec->loc, std::format("branch '{}' has no fields, given {}", rec->name, rec->args.size()));
                return {nullptr, {}};
            }
            return {make_num(tag, rec->loc), {}};
        }
        if (const size_t n = recs.at(rec->name).size() - 1; n != rec->args.size()) {
            add_error(rec->loc, std::format("branch '{}' has {} fields, given {}", rec->name, n, rec->args.size()));
            return {nullptr, {}};
        }
        auto r = std::make_shared<Expr>();
        r->op = ExprOp::record;
        r->loc = rec->loc;
        r->args.push_back(make_num(tag, rec->loc));
        r->args.insert(r->args.end(), rec->args.begin(), rec->args.end());
        return {r, rec->name};
    };
    auto is_ctor = [](const ExprPtr& e) { return e->name.starts_with("$") || Program::is_fact_type(e->name); };

    // A record built from its fields (rtype empty: its type is the analysis's to check).
    std::function<ExprPtr(const ExprPtr&, const std::string&)> pack = [&](const ExprPtr& rec0, const std::string& rtype0) -> ExprPtr {
        if (rec0->name == "nil") return make_num(0, rec0->loc);
        ExprPtr rec = rec0;
        std::string rtype = rtype0;
        if (is_ctor(rec0)) {
            auto [r, rt] = constructor(rec0, rtype0);
            if (!r) return make_num(0, rec0->loc);
            if (!is_record(r)) return r;
            rec = r;
            rtype = rt;
        }
        const std::vector<Attr>* fs = rtype.empty() ? nullptr : fields_of(rtype, rec);
        std::vector<ExprPtr> args;
        for (size_t i = 0; i < rec->args.size(); i++) {
            const auto& f = rec->args[i];
            if (f->op == ExprOp::unnamed) {
                add_error(f->loc, std::format("'_' in a {} that is made, not read", Program::is_fact_type(rtype) ? "fact" : "record"));
            }
            args.push_back(is_record(f) ? pack(f, fs ? (*fs)[i].record : std::string()) : lower_expr(f));
        }
        return make_fn("@pack", rec->loc, std::move(args), fs ? rtype : std::string());
    };

    lower_expr = [&](const ExprPtr& e) -> ExprPtr {
        if (!e) return e;
        if (is_record(e)) return pack(e, {});
        if (e->op == ExprOp::aggregate) {
            for (auto& a: e->args) a = lower_expr(a);
            lower_body(e->body);
            return e;
        }
        for (auto& a: e->args) a = lower_expr(a);
        return e;
    };

    // The constraints reading a record's fields from v (bound).
    std::function<void(const ExprPtr&, const ExprPtr&, const std::string&, std::vector<Literal>&)> unpack =
        [&](const ExprPtr& v, const ExprPtr& rec0, const std::string& rtype0, std::vector<Literal>& out) {
        if (rec0->name == "nil") {
            out.push_back(constraint(make_fn("=", rec0->loc, {v, make_num(0, rec0->loc)})));
            return;
        }
        ExprPtr rec = rec0;
        std::string rtype = rtype0;
        if (is_ctor(rec0)) {
            auto [r, rt] = constructor(rec0, rtype0);
            if (!r) return;
            if (!is_record(r)) {   // an enumeration's: its tag
                out.push_back(constraint(make_fn("=", rec0->loc, {v, r})));
                return;
            }
            rec = r;
            rtype = rt;
        }
        // rtype empty: a variable's record whose type no atom tells; its
        // fields' kinds are the analysis's to infer.
        const std::vector<Attr>* fs = rtype.empty() ? nullptr : fields_of(rtype, rec);
        if (!fs && !rtype.empty()) return;
        // Not nil (a record of no fields has nothing to fail on).
        out.push_back(constraint(make_fn("!=", rec->loc, {v, make_num(0, rec->loc)})));
        for (size_t i = 0; i < rec->args.size(); i++) {
            const auto& f = rec->args[i];
            auto read = make_fn("@rf", f->loc, {v, make_num(int64_t(i), f->loc)},
                                fs ? std::string(ee::to_string((*fs)[i].kind)) : std::string());
            if (fs && Program::is_fact_type(rtype)) read->domain = (*fs)[i].domain;
            if (f->op == ExprOp::unnamed) continue;
            if (is_record(f)) {
                if (f->name == "nil") {
                    out.push_back(constraint(make_fn("=", f->loc, {read, make_num(0, f->loc)})));
                    continue;
                }
                auto w = make_var(std::format("$r{}", ++fresh), f->loc);
                out.push_back(constraint(make_fn("=", f->loc, {w, read})));
                unpack(w, f, fs ? (*fs)[i].record : std::string(), out);
            }
            else if (f->op == ExprOp::var) {
                out.push_back(constraint(make_fn("=", f->loc, {f, read})));
            }
            else {
                out.push_back(constraint(make_fn("=", f->loc, {read, lower_expr(f)})));
            }
        }
    };

    lower_body = [&](std::vector<Literal>& body) {
        std::vector<Literal> extra;
        // `v = [...]` (either way round), decided below.
        std::vector<std::pair<ExprPtr, ExprPtr>> pending;
        std::map<std::string, std::string> var_record;   // a variable's record type, where an atom says
        for (auto& l: body) {
            if (l.kind == LitKind::atom || l.kind == LitKind::negation) {
                for (size_t i = 0; i < l.atom.args.size(); i++) {
                    auto& a = l.atom.args[i];
                    const std::string rt = attr_record(l.atom, i);
                    if (is_record(a) && a->name != "nil" && rt.empty() && attr_of(l.atom, i)) {
                        add_error(a->loc, std::format("attribute {} of '{}' is not a record", i + 1, l.atom.rel));
                        continue;
                    }
                    if (a->op == ExprOp::var && !rt.empty()) var_record.emplace(a->name, rt);
                    if (!is_record(a)) {
                        a = lower_expr(a);
                    }
                    else if (l.kind == LitKind::negation) {
                        a = pack(a, rt);
                    }
                    else if (a->name == "nil") {
                        a = make_num(0, a->loc);
                    }
                    else {
                        auto v = make_var(std::format("$r{}", ++fresh), a->loc);
                        if (!rt.empty()) var_record.emplace(v->name, rt);
                        unpack(v, a, rt, extra);
                        a = v;
                    }
                }
            }
            else {
                auto& c = l.cond;
                if (c->op == ExprOp::functor && c->name == "=" && c->args.size() == 2) {
                    auto x = c->args[0], y = c->args[1];
                    if (is_record(x) && y->op == ExprOp::var) std::swap(x, y);
                    if (x->op == ExprOp::var && is_record(y) && y->name != "nil") {
                        pending.emplace_back(x, y);
                        l.cond = nullptr;   // dropped below
                        continue;
                    }
                }
                c = lower_expr(c);
            }
        }
        std::erase_if(body, [](const Literal& l) { return l.kind == LitKind::constraint && !l.cond; });
        for (auto& l: extra) body.push_back(std::move(l));

        // The bound variables: an atom's, then those an equality binds from them.
        auto bound = [&] {
            std::set<std::string> g;
            for (const auto& l: body) {
                if (l.kind == LitKind::atom) {
                    for (const auto& a: l.atom.args) {
                        if (a->op == ExprOp::var) g.insert(a->name);
                    }
                }
            }
            for (bool more = true; more;) {
                more = false;
                for (const auto& l: body) {
                    if (l.kind != LitKind::constraint || l.cond->name != "=" || l.cond->args.size() != 2) continue;
                    for (int side = 0; side < 2; side++) {
                        const auto& x = l.cond->args[size_t(side)];
                        const auto& y = l.cond->args[size_t(1 - side)];
                        if (x->op != ExprOp::var || g.contains(x->name)) continue;
                        std::set<std::string> need;
                        record_vars(y, need);
                        if (std::ranges::all_of(need, [&](const std::string& n) { return g.contains(n); })) {
                            g.insert(x->name);
                            more = true;
                        }
                    }
                }
            }
            return g;
        };
        while (!pending.empty()) {
            const auto g = bound();
            bool progress = false;
            for (size_t k = 0; k < pending.size(); k++) {
                auto [v, rec] = pending[k];
                std::set<std::string> need;
                record_vars(rec, need);
                const bool fields_bound = std::ranges::all_of(need, [&](const std::string& n) { return g.contains(n); });
                const bool last = !progress && k + 1 == pending.size();
                if (g.contains(v->name) && (!fields_bound || has_unnamed(rec))) {
                    auto it = var_record.find(v->name);
                    std::vector<Literal> out;
                    unpack(v, rec, it == var_record.end() ? std::string() : it->second, out);
                    for (auto& l: out) body.push_back(std::move(l));
                }
                else if (fields_bound || last) {
                    auto it = var_record.find(v->name);
                    body.push_back(constraint(make_fn("=", rec->loc, {v, pack(rec, it == var_record.end() ? std::string() : it->second)})));
                }
                else {
                    continue;
                }
                pending.erase(pending.begin() + std::ptrdiff_t(k));
                progress = true;
                break;
            }
            // Equalities between variables share a record type.
            for (const auto& l: body) {
                if (l.kind != LitKind::constraint || l.cond->name != "=" || l.cond->args.size() != 2) continue;
                const auto& x = l.cond->args[0];
                const auto& y = l.cond->args[1];
                if (x->op != ExprOp::var || y->op != ExprOp::var) continue;
                if (auto it = var_record.find(x->name); it != var_record.end()) var_record.emplace(y->name, it->second);
                if (auto it = var_record.find(y->name); it != var_record.end()) var_record.emplace(x->name, it->second);
            }
        }
    };

    for (auto& r: program.rules) {
        lower_body(r.body);
        for (size_t i = 0; i < r.head.args.size(); i++) {
            auto& a = r.head.args[i];
            const std::string rt = attr_record(r.head, i);
            if (is_record(a) && a->name != "nil" && rt.empty() && attr_of(r.head, i)) {
                add_error(a->loc, std::format("attribute {} of '{}' is not a record", i + 1, r.head.rel));
                continue;
            }
            a = is_record(a) ? pack(a, rt) : lower_expr(a);
        }
    }
    for (const auto& name: facts) recs.erase(name);
}

namespace {

namespace dl = memoria::sql::ir::datalog;   // the tree's schemas (lib/ir/datalog.logos)
using logos::idl::overloaded;
using Tree = logos::writ::Writ;

// A text for the parser, and its tree.
std::expected<ProgramText, DatalogError> expanded(std::string_view source);
std::expected<Tree, DatalogError> parsed(std::string_view text, const DatalogState& places);

// The reader of the parse's tree (docs/sql-engine-design.md, 6.7): the program's
// items into the builder; a body split into rules (DNF). It reads the tree through
// the sql-ir views (docs/sql-ir-design.md, R3).
class Reader {
public:
    Reader(DatalogState& st, std::vector<DatalogTable>* tables, const DatalogLibrary* library): st_(st), tables_(tables), library_(library) {}

    // Where an expression begins in the source, and where it ends.
    size_t offset(const dl::Expr& e) const noexcept
    {
        return e.visit([&](const auto& x) { return st_.origin(tom::span_start(uint64_t(x.span()))); });
    }
    size_t end_offset(const dl::Expr& e) const noexcept
    {
        return e.visit([&](const auto& x) { return st_.origin(tom::span_start(uint64_t(x.span())) + tom::span_length(uint64_t(x.span()))); });
    }

    void program(const dl::Program& root)
    {
        each(root.items(), [&](const dl::Item& i) {
            if (const auto* u = i.get_if<dl::Use>()) use(std::string(u->name()), at(*u));
        });
        collect(root.items(), nullptr, globals_, {});
        if (st_.wrong()) return;     // one of the texts it uses cannot be read
        each(root.items(), [&](const dl::Item& i) { item(i); });
    }

private:
    template <typename V>
    Loc at(const V& n) const noexcept
    {
        if constexpr (requires { n.span(); }) {
            return st_.loc(tom::span_start(uint64_t(n.span())));
        }
        else {
            return st_.loc(tom::span_start(uint64_t(n.visit([](const auto& x) { return x.span(); }))));
        }
    }

    // A sequence's elements, those that hold a node of their type.
    template <typename T, typename F>
    static void each(const logos::idl::Seq<T>& xs, F&& f)
    {
        for (uint64_t k = 0; k < xs.size(); k++) {
            const T x = xs[k];
            if constexpr (requires { x.visit([](const auto&) {}); }) {
                if (!x) continue;
            }
            f(x);
        }
    }

    // A LIST's elements of the type its place says; another node is skipped.
    template <typename V>
    static std::vector<V> elements(const dl::List& l)
    {
        std::vector<V> r;
        const auto xs = l.items();
        for (uint64_t k = 0; k < xs.size(); k++) {
            if (auto v = V::view(xs[k])) r.push_back(std::move(*v));
        }
        return r;
    }

    template <typename V>
    static std::vector<V> elements(const std::optional<dl::List>& l)
    {
        return l ? elements<V>(*l) : std::vector<V>{};
    }

    // A qualified name's text (a.b.c).
    static std::string qname(const dl::QName& n)
    {
        std::string r;
        each(n.items(), [&](const dl::NameRef& p) {
            if (!r.empty()) r += '.';
            r += p.value();
        });
        return r;
    }

    std::vector<Attr> attrs(const std::optional<dl::List>& l) const
    {
        std::vector<Attr> r;
        for (const auto& a: elements<dl::Attr>(l)) {
            Attr x;
            x.name = std::string(a.name());
            x.type_name = resolve_type(std::string(a.ty()));
            r.push_back(std::move(x));
        }
        return r;
    }

    // ---- components (docs/sql-engine-design.md, 5.2.1, V7.1)

    // A component's definition: its node, the components defined in it, and
    // the scope it is defined in (a component's name is looked up from there out).
    struct CompDef {
        dl::CompDef node;
        const CompDef* parent{};
        std::map<std::string, CompDef, std::less<>> nested;
        std::vector<std::string> params;
        std::vector<dl::Formal> given;           // the relations it takes
        const ProgramSource* from{};             // the text it is in
        std::string library;                     // that text's name, if it is the library's
        std::string name() const { return library.empty() || parent ? std::string(node.name()) : library + "." + std::string(node.name()); }
    };

    using Names = std::map<std::string, std::string, std::less<>>;

    // An instance being expanded: its path's prefix, the relations, types and labels it
    // declares (relative names, a nested instance's under its name), the relations it was given, the enclosing one.
    struct Inst {
        std::string prefix;
        std::set<std::string, std::less<>> rels;
        std::set<std::string, std::less<>> types;
        std::set<std::string, std::less<>> labels;
        Names given;
        const Inst* outer{};
    };

    // The context of the items being read: the instance, the component's type
    // arguments and the relations given to it, the component (for its nested components), the relations whose
    // inherited clauses are overridden.
    struct Ctx {
        const Inst* inst{};
        Names targs;
        Names given;
        const CompDef* def{};
        std::set<std::string, std::less<>> overridden;
    };

    // A text that is not the program's own: the library's, or a definition that was kept.
    struct Loaded {
        std::string source;
        ProgramText text;
        std::optional<ProgramSource> as;
        std::optional<Tree> tree;
    };

    // While it lives the places are those of a component's text.
    class In {
    public:
        In(DatalogState& st, const ProgramSource* s): st_(st), was_(st.reading()) { st_.read(s); }
        ~In() { st_.read(was_); }
        In(const In&) = delete;

    private:
        DatalogState& st_;
        const ProgramSource* was_;
    };

    void collect(const logos::idl::Seq<dl::Item>& items, const CompDef* parent, std::map<std::string, CompDef, std::less<>>& into, const std::string& library)
    {
        each(items, [&](const dl::Item& it) {
            const auto* i = it.get_if<dl::CompDef>();
            if (!i) return;
            const std::string nm = (parent || library.empty() ? "" : library + ".") + std::string(i->name());
            if (into.contains(nm)) {
                st_.add_error(at(*i), std::format("component '{}' is defined twice", nm));
                return;
            }
            auto& d = into[nm];
            d.node = *i;
            d.parent = parent;
            d.from = st_.reading();
            d.library = library;
            for (const auto& p: elements<dl::NameRef>(i->params())) d.params.emplace_back(p.value());
            d.given = elements<dl::Formal>(i->given());
            for (size_t k = 0; k < d.given.size(); k++) {
                const auto of = d.given[k].name();
                if (std::ranges::contains(d.given | std::views::take(k), of.value(), [](const dl::Formal& f) { return f.name().value(); })) {
                    st_.add_error(at(of), std::format("component '{}' takes two relations '{}'", nm, of.value()));
                }
            }
            each(i->items(), [&](const dl::Item& in) {
                if (const auto* u = in.get_if<dl::Use>()) st_.add_error(at(*u), "'.use' in a component: a text is used at the top");
                const auto* r = in.get_if<dl::Decl>();
                if (!r) return;
                for (const auto& n: elements<dl::NameRef>(r->name())) {
                    if (std::ranges::contains(d.given, n.value(), [](const dl::Formal& f) { return f.name().value(); })) {
                        st_.add_error(at(n), std::format("component '{}' declares the relation '{}', which it is given", nm, n.value()));
                    }
                }
            });
            if (!parent && !st_.reading()->begins.text) {     // it is written here, and not kept already
                const auto span = uint64_t(i->span());
                st_.program.components[nm] = {st_.source(tom::span_start(span), tom::span_length(span)), st_.program.file, at(*i)};
            }
            collect(i->items(), &d, d.nested, library);
        });
    }

    // Reads a text that is not the program's own: its components are among `globals_` then.
    void load(std::string source, const std::string& file, Loc begins, const std::string& library)
    {
        st_.program.texts.push_back(file);
        begins.text = uint32_t(st_.program.texts.size());
        Loaded& l = *loaded_.emplace_back(std::make_unique<Loaded>());
        l.source = std::move(source);
        auto text = expanded(l.source);
        if (text) l.text = std::move(*text);
        else l.text.text = l.source;
        l.as.emplace(l.source, l.text, begins);
        const In in(st_, &*l.as);
        const auto refused = [&](const DatalogError& e) { st_.add_error({e.loc.line, e.loc.column, begins.text}, e.what, e.code, e.hint); };
        if (!text) return refused(text.error());
        auto tree = parsed(l.text.text, st_);
        if (!tree) return refused(tree.error());
        l.tree.emplace(std::move(*tree));
        const auto root = dl::Program::view(l.tree->root_object());
        if (!root) return;
        each(root->items(), [&](const dl::Item& i) {
            if (const auto* u = i.get_if<dl::Use>()) use(std::string(u->name()), at(*u));
            else if (!i.get_if<dl::CompDef>() && !i.get_if<dl::PragmaItem>()) st_.add_error(at(i), "a text of the library has components only");
        });
        collect(root->items(), nullptr, globals_, library);
    }

    // `.use time`: what was used before is used as it was.
    void use(const std::string& name, Loc where)
    {
        if (used_.contains(name)) return;
        const std::string* const kept = st_.known ? st_.known->uses.get(name) : nullptr;
        std::optional<std::string> text;
        if (kept) {
            text = *kept;
        }
        else if (!library_) {
            return st_.add_error(where, std::format("'.use {}': there is no library here, whose text is kept with the program", name), "0A000",
                                 "The components can be written into the program.");
        }
        else if (!(text = library_->text(name))) {
            return st_.add_error(where, library_->lacks(name));
        }
        used_.insert(name);
        if (!kept) st_.program.uses.emplace(name, *text);
        load(std::move(*text), std::format("{}{}.dl", LIBRARY_FILES, name), {1, 1, 0}, name);
    }

    const CompDef* find_comp(std::string_view nm, const CompDef* from)
    {
        for (const CompDef* d = from; d; d = d->parent) {
            if (auto it = d->nested.find(nm); it != d->nested.end()) return &it->second;
        }
        const size_t dot = nm.find('.');
        const std::string full = (from && !from->library.empty() && dot == nm.npos ? from->library + "." : "") + std::string(nm);
        const auto there = [&]() -> const CompDef* {
            const auto it = globals_.find(full);
            return it == globals_.end() ? nullptr : &it->second;
        };
        if (const auto* d = there(); d || !st_.known) return d;
        if (const size_t at = full.find('.'); at != full.npos) {
            if (const std::string text = full.substr(0, at); !used_.contains(text) && st_.known->uses.contains(text)) use(text, {});
        }
        else if (const auto* c = st_.known->components.get(full)) {
            load(c->text, c->file, c->loc, {});
        }
        return there();
    }

    // What a relation is called in the context, and whether it is one that the component was given.
    std::pair<std::string, bool> name_of(const std::string& nm) const
    {
        if (const auto it = ctx_.given.find(nm); it != ctx_.given.end()) return {it->second, true};
        for (const Inst* i = ctx_.inst; i; i = i->outer) {
            if (i->rels.contains(nm)) return {i->prefix + nm, false};
            if (i == ctx_.inst) continue;
            if (const auto it = i->given.find(nm); it != i->given.end()) return {it->second, true};
        }
        return {nm, false};
    }

    // A relation's name in the context: the innermost instance declaring it, else global.
    std::string resolve_rel(const std::string& nm) const { return name_of(nm).first; }

    // The same, for one that is written to: what a component was given it only reads.
    std::string written(const std::string& nm, Loc where, std::string_view how)
    {
        auto [name, given] = name_of(nm);
        if (given) {
            st_.add_error(where, std::format("component '{}' {} '{}', which it is given: it reads that, and has relations of its own for what it says",
                                             ctx_.def ? ctx_.def->name() : std::string(), how, nm));
        }
        return name;
    }

    std::string resolve_label(const std::string& nm) const
    {
        for (const Inst* i = ctx_.inst; i; i = i->outer) {
            if (i->labels.contains(nm)) return i->prefix + nm;
        }
        return nm;
    }

    std::string resolve_type(const std::string& nm) const
    {
        if (auto it = ctx_.targs.find(nm); it != ctx_.targs.end()) return it->second;
        for (const Inst* i = ctx_.inst; i; i = i->outer) {
            if (i->types.contains(nm)) return i->prefix + nm;
        }
        return nm;
    }

    struct Ref {
        const CompDef* def{};
        Names targs;
        Names given;
    };

    // A component reference's definition, type arguments and relations (resolved in the context). `looked_at`: the relations are to be checked.
    std::optional<Ref> comp_of(const dl::CompRef& ref, bool looked_at)
    {
        const std::string nm = qname(ref.name());
        const CompDef* d = find_comp(nm, ctx_.def);
        if (!d) {
            const std::string text = nm.substr(0, nm.find('.'));
            const bool there = nm.contains('.') && !used_.contains(text) && library_ && std::ranges::contains(library_->names, text);
            std::string has;
            for (const auto& [name, c]: globals_) {
                if (!c.library.empty() && c.library == text) has += (has.empty() ? ": the library's text has " : ", ") + name;
            }
            st_.add_error(at(ref), std::format("component '{}' is not defined{}", nm, there ? std::format(": '.use {}' brings it in", text) : has));
            return std::nullopt;
        }
        std::vector<std::string> args;
        for (const auto& a: elements<dl::QName>(ref.args())) args.push_back(resolve_type(qname(a)));
        if (args.size() != d->params.size()) {
            st_.add_error(at(ref), std::format("component '{}' takes {} type {}, given {}", nm, d->params.size(), d->params.size() == 1 ? "argument" : "arguments", args.size()));
            return std::nullopt;
        }
        Ref r{d, {}, {}};
        for (size_t i = 0; i < args.size(); i++) r.targs[d->params[i]] = args[i];
        const auto rels = elements<dl::QName>(ref.given());
        if (rels.size() != d->given.size()) {
            std::string takes;
            for (const auto& f: d->given) takes += (takes.empty() ? ", " : " and ") + std::string(f.name().value());
            st_.add_error(at(ref), std::format("component '{}' takes {} {}{}, given {}", nm, d->given.size(), d->given.size() == 1 ? "relation" : "relations", takes, rels.size()));
            return std::nullopt;
        }
        for (size_t i = 0; i < rels.size(); i++) {
            const std::string name(d->given[i].name().value());
            r.given[name] = resolve_rel(qname(rels[i]));
            if (!looked_at) continue;
            Names was = std::exchange(ctx_.targs, r.targs);
            st_.given.push_back({at(ref), d->name(), name, attrs(d->given[i].args()), r.given[name]});
            ctx_.targs = std::move(was);
        }
        return r;
    }

    // What an instance of the component declares (its bases' and nested instances' too).
    void declared(const CompDef& d, Inst& into, std::vector<const CompDef*> in = {})
    {
        if (in.size() > MaxCompDepth || std::ranges::contains(in, &d) || made_ > MaxCompItems) return;     // expand() says it
        in.push_back(&d);
        const In text(st_, d.from);
        Ctx saved = ctx_;
        ctx_.def = &d;
        for (const auto& b: elements<dl::CompRef>(d.node.bases())) {
            if (const auto c = comp_of(b, false)) declared(*c->def, into, in);
        }
        each(d.node.items(), [&](const dl::Item& it) {
            made_++;
            if (const auto* i = it.get_if<dl::Decl>()) {
                for (const auto& r: elements<dl::NameRef>(i->name())) into.rels.emplace(r.value());
            }
            else if (const auto* t = it.get_if<dl::TypeDef>()) {
                into.types.emplace(t->name().value());
            }
            else if (const auto* x = it.get_if<dl::Clause>()) {
                if (const auto l = x->name()) into.labels.insert(qname(*l));
            }
            else if (const auto* n = it.get_if<dl::Init>()) {
                if (const auto c = comp_of(n->value(), false)) {
                    Inst sub;
                    declared(*c->def, sub, in);
                    const std::string j(n->name());
                    for (const auto& r: sub.rels) into.rels.insert(j + "." + r);
                    for (const auto& t: sub.types) into.types.insert(j + "." + t);
                    for (const auto& l: sub.labels) into.labels.insert(j + "." + l);
                }
            }
        });
        ctx_ = saved;
    }

    // `.init j = C<...>(...)` in the context: the instance's items expanded.
    void instantiate(const dl::Init& init)
    {
        const std::string j(init.name());
        const Loc where = at(init);
        auto c = comp_of(init.value(), true);
        if (!c) return;
        if (!may_expand(*c->def, where, "instantiates")) return;
        auto inst = std::make_unique<Inst>();
        inst->prefix = (ctx_.inst ? ctx_.inst->prefix : std::string()) + j + ".";
        inst->outer = ctx_.inst;
        struct Inside {
            std::string& now;
            std::string was;
            ~Inside() { now = std::move(was); }
        } const inside{st_.inside, st_.inside};
        if (inside.was.empty()) st_.inside = std::format(", in '{}' of {}:{}:{}", j, st_.program.file_of(where), where.line, where.column);
        Ctx saved = ctx_;
        ctx_.targs = c->targs;
        declared(*c->def, *inst);
        const auto there = [&](const std::string& r) { return st_.program.find_rel(inst->prefix + r) >= 0 || (st_.known && st_.known->find_rel(inst->prefix + r) >= 0); };
        if (std::ranges::any_of(inst->rels, there)) {
            const std::string is = inst->prefix.substr(0, inst->prefix.size() - 1);
            if (ee::text_in(st_.program.file).empty() || std::ranges::any_of(inst->rels, [&](const std::string& r) { return st_.program.find_rel(inst->prefix + r) >= 0; })) {
                ctx_ = saved;
                return st_.add_error(where, ee::instance_there(is));
            }
            st_.program.again.emplace_back(is, where);      // whether it is there still the machine knows
        }
        inst->given = c->given;
        ctx_.inst = inst.get();
        expand(*c->def, c->targs, c->given, {});
        ctx_ = saved;
        instances_.push_back(std::move(inst));
    }

    // A component in itself has no end, and one that has another twice, that one another twice, and so on, has none that is waited for.
    bool may_expand(const CompDef& d, Loc where, std::string_view how)
    {
        if (const auto it = std::ranges::find(expanding_, &d); it != expanding_.end()) {
            st_.add_error(where, std::format("component '{}' {} itself{}", d.name(), how, std::next(it) == expanding_.end() ? "" : ", by way of others"));
            return false;
        }
        if (expanding_.size() >= MaxCompDepth) {
            st_.add_error(where, std::format("components in one another deeper than {}", MaxCompDepth));
            return false;
        }
        return !too_many(where);
    }

    bool too_many(Loc where)
    {
        if (made_ <= MaxCompItems) return false;
        if (!std::exchange(too_many_, true)) st_.add_error(where, std::format("the components make more than {} items", MaxCompItems));
        return true;
    }

    // A component's items in the current instance: its bases' first (their clauses
    // of a relation it overrides dropped), then its own. A phase named in it ends with it.
    void expand(const CompDef& d, const Names& targs, const Names& given, const std::set<std::string, std::less<>>& overridden)
    {
        expanding_.push_back(&d);
        const In text(st_, d.from);
        const std::string phase = phase_;
        Ctx saved = ctx_;
        ctx_.def = &d;
        ctx_.targs = targs;
        ctx_.given = given;
        std::set<std::string, std::less<>> own;
        each(d.node.items(), [&](const dl::Item& it) {
            if (const auto* o = it.get_if<dl::Override>()) own.emplace(o->name());
        });
        auto down = overridden;
        down.insert(own.begin(), own.end());
        for (const auto& b: elements<dl::CompRef>(d.node.bases())) {
            if (auto c = comp_of(b, true); c && may_expand(*c->def, at(b), "inherits")) {
                expand(*c->def, c->targs, c->given, down);
            }
        }
        ctx_.overridden = overridden;
        each(d.node.items(), [&](const dl::Item& i) {
            made_++;
            if (!too_many(at(d.node))) item(i);
        });
        ctx_ = saved;
        phase_ = phase;
        expanding_.pop_back();
    }

    // A name as SQL reads it, and whether it was quoted.
    static std::optional<std::pair<std::string, bool>> sql_name(const dl::Expr& e)
    {
        if (const auto* v = e.get_if<dl::Var>()) {
            std::string r(v->name());
            for (char& c: r) c = char(std::tolower(uint8_t(c)));
            return std::pair{std::move(r), false};
        }
        if (const auto* q = e.get_if<dl::StrConst>()) return std::pair{unquote(q->value()), true};
        return std::nullopt;
    }
    static bool is_word(const dl::Expr& e, std::string_view w)
    {
        const auto n = e.get_if<dl::Var>() ? sql_name(e) : std::nullopt;
        return n && n->first == w;
    }

    void table(const dl::Table& x)
    {
        if (!tables_) return st_.add_error(at(x), "'.table' names an SQL table that a view reads: there are none here");
        if (ctx_.inst) return st_.add_error(at(x), "'.table' in a component: a program's tables are named outside of them", "0A000");
        DatalogTable t;
        const auto span = uint64_t(x.span());
        t.at = st_.origin(tom::span_start(span));
        t.end = st_.origin(tom::span_start(span) + tom::span_length(span));
        const auto parts = elements<dl::Expr>(x.name());
        if (parts.size() > 2) return st_.add_error(at(x), "a table's name has at most a schema before it", "42601");
        t.name_at = offset(parts[0]);
        t.name_end = end_offset(parts.back());
        t.name = sql_name(parts.back())->first;
        if (parts.size() == 2) t.schema = sql_name(parts[0])->first;
        t.rel = parts.back().get_if<dl::Var>() ? std::string(parts.back().get_if<dl::Var>()->name()) : t.name;
        bool own = parts.back().get_if<dl::StrConst>() != nullptr;   // a quoted name need not be an identifier
        if (const auto alias = x.value()) {
            const auto as = elements<dl::Expr>(*alias);
            if (!is_word(as[0], "as") || !as[1].get_if<dl::Var>()) {
                return st_.add_error(at(x), std::format("after the name of the table '{}' comes 'as' and the relation's name, or its columns", t.name));
            }
            t.rel = std::string(as[1].get_if<dl::Var>()->name());
            t.renamed = true;
            own = false;
        }
        if (own && !identifier(t.rel)) {
            return st_.add_error(at(x), std::format("\"{}\" is not a relation's name", t.rel), "42601", "Give the relation a name of its own: .table \"...\" as r(...)");
        }
        RelDecl d;
        d.name = t.rel;
        d.loc = at(x);
        d.input = true;
        for (const auto& c: elements<dl::TableColumn>(x.items())) {
            DatalogTable::Column k;
            k.at = offset(c.name());
            k.end = end_offset(c.name());
            k.name = sql_name(c.name())->first;
            std::vector<dl::Expr> ws;
            if (const auto items = c.items()) each(*items, [&](const dl::Expr& w) { ws.push_back(w); });
            size_t i = 0;
            if (i + 1 < ws.size() && is_word(ws[i], "as") && sql_name(ws[i + 1])) {
                k.as = ws[i + 1].get_if<dl::Var>() ? std::string(ws[i + 1].get_if<dl::Var>()->name()) : sql_name(ws[i + 1])->first;
                i += 2;
            }
            if (i + 1 < ws.size() && is_word(ws[i], "not") && is_word(ws[i + 1], "null")) {
                k.null = DatalogTable::Column::Null::out;
                i += 2;
            }
            else if (i + 1 < ws.size() && is_word(ws[i], "is") && is_word(ws[i + 1], "null")) {
                k.null = DatalogTable::Column::Null::asked;
                i += 2;
            }
            else if (i < ws.size() && is_word(ws[i], "null")) {
                k.null = DatalogTable::Column::Null::only;
                i++;
            }
            else if (i + 1 < ws.size() && is_word(ws[i], "or") && !ws[i + 1].get_if<dl::Var>()) {
                k.null = DatalogTable::Column::Null::value;
                k.value = expr(ws[i + 1]);
                k.value_at = offset(ws[i + 1]);
                i += 2;
            }
            if (i < ws.size()) {
                return st_.add_error(at(c), std::format("column '{}': after its name come 'as' and a name, then 'or' and a constant, 'not null', 'null' or 'is null'", k.name));
            }
            Attr a;
            a.name = k.as.empty() ? k.name : k.as;
            a.type_name = "number";
            d.attrs.push_back(std::move(a));
            t.columns.push_back(std::move(k));
        }
        if (st_.program.find_rel(d.name) >= 0) return st_.add_error(d.loc, std::format("relation '{}' is declared twice", d.name), "42P07");
        st_.program.add_rel(std::move(d));
        tables_->push_back(std::move(t));
    }

    static bool identifier(std::string_view s)
    {
        return !s.empty() && !std::isdigit(uint8_t(s[0])) && std::ranges::all_of(s, [](char c) { return std::isalnum(uint8_t(c)) || c == '_'; });
    }

    void item(const dl::Item& n)
    {
        const std::string prefix = ctx_.inst ? ctx_.inst->prefix : std::string();
        n.visit(overloaded{
            [](const dl::CompDef&) {},    // collected
            [&](const dl::Init& x) { instantiate(x); },
            [](const dl::Override&) {},   // read by expand
            [](const dl::Use&) {},        // read first
            [](const dl::PragmaItem&) {},
            [&](const dl::Table& x) { table(x); },
            [&](const dl::Phase& x) {
                auto& ps = st_.program.phases;
                phase_ = std::string(x.name());
                if (std::ranges::find(ps, phase_) == ps.end()) {
                    ps.push_back(phase_);
                    st_.program.phased = at(x);
                }
            },
            [&](const dl::Budget& x) {
                uint64_t n = 0;
                const std::string v(x.value());
                const auto [end, bad] = std::from_chars(v.data(), v.data() + v.size(), n);
                if (bad != std::errc() || n == 0) {
                    st_.add_error(at(x), std::format("a budget is a number of levels, 1 or more, not {}", v));
                }
                st_.program.budgets.push_back({written(qname(x.name()), at(x), "has a budget for"), n, at(x)});
            },
            [&](const dl::Over& x) {
                // Facts of the machine's own relation: precedence is data.
                std::vector<std::string> labels;
                each(x.items(), [&](const dl::QName& n) { labels.push_back(resolve_label(qname(n))); });
                for (size_t i = 0; i + 1 < labels.size(); i++) {
                    Rule r;
                    r.loc = r.head.loc = at(x);
                    r.head.rel = "sys_over";
                    for (const auto& l: {labels[i], labels[i + 1]}) {
                        auto e = std::make_shared<Expr>();
                        e->op = ExprOp::constant;
                        e->text = l;
                        e->literal_string = true;
                        e->loc = at(x);
                        r.head.args.push_back(std::move(e));
                    }
                    st_.program.rules.push_back(std::move(r));
                }
            },
            [&](const dl::Decl& x) {
                const auto as = attrs(x.args());
                std::vector<DatalogState::Qualifier> quals;
                each(x.quals(), [&](const dl::Qual& q) {
                    q.visit(overloaded{
                        [&](const dl::Choice& c) {
                            DatalogState::Qualifier r{"choice-domain", at(c), {}, false};
                            each(c.items(), [&](const dl::List& k) {
                                auto& key = r.keys.emplace_back();
                                for (const auto& a: elements<dl::NameRef>(k)) key.emplace_back(a.value());
                            });
                            quals.push_back(std::move(r));
                        },
                        [&](const dl::Qualifier& v) { quals.push_back({v.value(), at(v), {}, v.op().has_value()}); },
                    });
                });
                for (const auto& r: elements<dl::NameRef>(x.name())) st_.add_decl(prefix + std::string(r.value()), at(r), as, quals);
            },
            [&](const dl::TypeDef& x) {
                const auto nm = x.name();
                if (const auto body = x.value()) {
                    body->visit(overloaded{
                        [&](const dl::AdtType& adt) {
                            std::vector<std::pair<std::string, std::vector<Attr>>> branches;
                            each(adt.items(), [&](const dl::AdtBranch& b) {
                                branches.emplace_back(std::string(b.name()), attrs(b.items()));
                            });
                            st_.add_adt(prefix + std::string(nm.value()), at(nm), std::move(branches));
                        },
                        [&](const dl::RecordType& rt) {
                            st_.add_record_type(prefix + std::string(nm.value()), at(nm), attrs(rt.items()));
                        },
                    });
                    return;
                }
                std::vector<std::string> parts;
                if (const auto ps = x.items()) {
                    ps->visit(overloaded{
                        [&](const dl::NameRef& p) { parts.push_back(resolve_type(std::string(p.value()))); },
                        [&](const dl::List& l) {
                            for (const auto& p: elements<dl::NameRef>(l)) parts.push_back(resolve_type(std::string(p.value())));
                        },
                    });
                }
                st_.add_type(prefix + std::string(nm.value()), at(nm), parts);
            },
            [&](const dl::Io& x) {
                std::vector<IoTarget> ts;
                each(x.items(), [&](const dl::IoTarget& t) {
                    IoTarget r{written(qname(t.name()), at(t), "has an " + std::string(x.op()) + " of"), at(t), {}};
                    if (const auto ps = t.params()) {
                        for (const auto& p: elements<dl::IoParam>(ps->items())) {
                            const auto v = p.value();
                            r.params.emplace_back(std::string(p.name()), v.starts_with('"') ? unquote(v) : std::string(v));
                        }
                    }
                    ts.push_back(std::move(r));
                });
                st_.add_io(x.op(), ts);
            },
            [&](const dl::Clause& x) {
                std::vector<Atom> heads;
                std::vector<std::string> of_heads;
                const auto body = x.body();
                renamed_.clear();
                const std::string label = x.name() ? resolve_label(qname(*x.name())) : std::string();
                if (x.name()) rename(*x.name(), qname(*x.name()) + ":", label + ":");       // its node has the colon
                tell_ = body && many(x);
                for (const auto& h: elements<dl::Head>(x.heads())) {
                    const auto* c = h.get_if<dl::Change>();
                    const dl::Atom a = c ? c->value() : *h.get_if<dl::Atom>();
                    // A clause of a relation the deriving component overrides: not inherited.
                    if (ctx_.overridden.contains(qname(a.name()))) return;
                    written(qname(a.name()), at(a), "writes into");
                    head_ = true;
                    heads.push_back(c ? change(*c) : atom(a));
                    head_ = false;
                    if (tell_) of_heads.push_back(text(h));
                }
                const size_t from = st_.program.rules.size();
                const Dnf all = body ? dnf(*body) : Dnf(1);
                st_.add_clause(std::move(heads), all);
                const size_t made = st_.program.rules.size() - from;
                for (size_t i = 0; i < made; i++) {
                    Rule& r = st_.program.rules[from + i];
                    r.phase = phase_;
                    r.label = label;
                    // One of many rules that the clause stands for has a text of its own, that it can be given again by.
                    if (body) r.text = made == 1 ? text(x) : (label.empty() ? "" : label + ": ") + of_heads[i % of_heads.size()] + " :- " + all[i / of_heads.size()].text + ".";
                }
            },
        });
    }

    // A body's disjunctions are multiplied out into rules: a conjunction
    // of n disjunctions makes 2^n (M-R13: 26 ran out of memory). Up to
    // MaxBodyRules a clause.
    static constexpr size_t MaxBodyRules = 4096;

    Dnf dnf(const dl::Disj& n)
    {
        Dnf r;
        bool over = false;
        each(n.items(), [&](const dl::Conj& c) {
            if (over) return;
            for (auto& conj: dnf(c)) r.push_back(std::move(conj));
            if (r.size() > MaxBodyRules) over = true;
        });
        if (over) {
            st_.add_error(at(n), std::format("a body of more than {} alternatives (disjunctions multiplied out)", MaxBodyRules));
            return Dnf(1);
        }
        return r;
    }

    Dnf dnf(const dl::Conj& n)
    {
        Dnf r(1);
        bool over = false;
        each(n.items(), [&](const dl::Term& t) {
            if (over) return;
            Dnf d = t.visit(overloaded{
                [&](const dl::Disj& x) { return dnf(x); },
                [&](const auto& x) {
                    Dnf one(1);
                    one[0].body.push_back(literal(dl::Literal(x)));
                    if (tell_) one[0].text = text(x);
                    return one;
                },
            });
            if (r.size() * d.size() > MaxBodyRules) {
                over = true;
                return;
            }
            r = dnf_and(r, d);
        });
        if (over) {
            st_.add_error(at(n), std::format("a body of more than {} alternatives (disjunctions multiplied out)", MaxBodyRules));
            return Dnf(1);
        }
        return r;
    }

    // Whether the clause is as many rules: it has heads, or a `;` that is not in an aggregate.
    bool many(const dl::Clause& c)
    {
        size_t heads = 0, bodies = 0;
        bool inner = false;
        for ([[maybe_unused]] const auto& h: elements<dl::Head>(c.heads())) heads++;
        each(c.body()->items(), [&](const dl::Conj& conj) {
            bodies++;
            each(conj.items(), [&](const dl::Term& t) { inner |= t.get_if<dl::Disj>() != nullptr; });
        });
        return heads > 1 || bodies > 1 || inner;
    }

    // A name in a clause of an instance is another in the machine.
    template<class Node>
    void rename(const Node& n, std::string_view was, const std::string& is)
    {
        if (was == is) return;
        const auto span = uint64_t(n.span());
        renamed_[tom::span_start(span)] = {tom::span_length(span), is};
    }

    // A node's text, as written, with the names that the machine has.
    template<class Node>
    std::string text(const Node& n)
    {
        uint64_t span{};
        if constexpr (requires { n.span(); }) span = uint64_t(n.span());
        else span = n.visit([](const auto& x) { return uint64_t(x.span()); });
        size_t from = tom::span_start(span);
        const size_t end = from + tom::span_length(span);
        std::string r;
        for (auto it = renamed_.lower_bound(from); it != renamed_.end() && it->first < end; ++it) {
            r += st_.source(from, it->first - from) + it->second.second;
            from = it->first + it->second.first;
        }
        return r + st_.source(from, end - from);
    }

    Literal literal(const dl::Literal& n)
    {
        return n.visit(overloaded{
            [&](const dl::Atom& x) { return positive(atom(x)); },
            [&](const dl::Change& x) { return positive(change(x)); },
            [&](const dl::NegLit& x) {
                const auto v = x.value();
                if (const auto* a = v.get_if<dl::Atom>()) return negation(atom(*a));
                return constraint(st_.functor("not", {}, {condition(v)}));
            },
            [&](const auto&) { return constraint(condition(n)); },
        });
    }

    ExprPtr condition(const dl::Literal& n)
    {
        return n.visit(overloaded{
            [&](const dl::Cmp& x) {
                const auto rhs = x.rhs();
                return st_.functor(rhs.op(), at(rhs), {expr(x.lhs()), expr(rhs.rhs())});
            },
            [&](const dl::Pred& x) { return st_.functor(x.name(), at(x), {expr(x.lhs()), expr(x.rhs())}); },
            [&](const dl::BoolLit& x) { return st_.functor(x.value(), at(x), {}); },   // true, false
            [&](const auto& x) { return st_.variable("_", at(x)); },   // an atom: not a condition (the grammar's bug)
        });
    }

    Atom change(const dl::Change& n)
    {
        Atom a = atom(n.value());
        const auto side = n.op();
        a.change = side == "+!" ? '!' : side == "!" ? 'n' : side[0];
        if (side == "dated") {
            a.rel = std::string(ee::DATED) + a.rel;
            a.change = 0;
        }
        else if (side != "+" && side != "-" && side != "+!" && side != "!" && side != "may" && side != "gap") {
            st_.add_error(at(n), std::format("'{}' before '{}': only `may`, `gap` or `dated` can be there; or a comma is missing", side, a.rel));
        }
        a.loc = at(n);
        return a;
    }

    Atom atom(const dl::Atom& n)
    {
        Atom a;
        const std::string name = qname(n.name());
        a.rel = resolve_rel(name);
        rename(n.name(), name, a.rel);
        a.loc = at(n);
        const auto given = elements<dl::Expr>(n.args());
        for (const auto& x: given) {
            const auto* c = x.get_if<dl::Named>();
            if (c) {
                const dl::Expr of = c->name();
                a.names.push_back(of.get_if<dl::Var>() ? std::string(of.get_if<dl::Var>()->name()) : sql_name(of).value_or(std::pair(std::string(), true)).first);
            }
            a.args.push_back(expr(c ? dl::Expr(c->value()) : x));
        }
        if (!a.names.empty() && a.names.size() != a.args.size()) {
            st_.add_error(a.loc, std::format("the arguments of '{}' are by their columns' names or by their places, not both", name));
            a.names.clear();
        }
        if (st_.open && st_.own()) open(n, a, given);
        // Some of a machine's own relations are there once a text names them.
        if (a.rel.starts_with("sys_") && st_.program.find_rel(a.rel) < 0 && !(st_.known && st_.known->find_rel(a.rel) >= 0)) {
            for (RelDecl& d: ee::relations_with(a.rel)) {
                d.loc = a.loc;
                st_.program.add_rel(std::move(d));
            }
        }
        if (!ctx_.inst || a.rel != "sys_over") return a;
        // Labels that are written out are the instance's.
        size_t i = 0;
        for (const auto& x: elements<dl::Expr>(n.args())) {
            Expr& e = *a.args[i++];
            if (const auto* c = x.get_if<dl::StrConst>()) {
                e.text = resolve_label(e.text);
                rename(*c, c->value(), '"' + e.text + '"');
            }
        }
        return a;
    }

    // An atom for who finds its relation elsewhere.
    void open(const dl::Atom& n, const Atom& a, const std::vector<dl::Expr>& given)
    {
        const auto begins = [](const auto& x) { return tom::span_start(uint64_t(x.span())); };
        const auto ends = [](const auto& x) { return tom::span_start(uint64_t(x.span())) + tom::span_length(uint64_t(x.span())); };
        const std::string_view text = st_.reading()->text->text;
        OpenProgram::Atom r{.rel = a.rel, .at = begins(n.name()), .counted = counted_ > 0, .head = head_, .loc = a.loc};
        // The name's own parts: its node may end with what the parser skipped.
        each(n.name().items(), [&](const dl::NameRef& p) { r.end = begins(p) + p.value().size(); });
        // The next `(` or comma after what is skipped and the parentheses around an argument.
        const auto next = [&](size_t i, char c) {
            for (; i < text.size() && text[i] != c; i++) {
                if (text.substr(i).starts_with("//")) i = std::min(text.find('\n', i), text.size());
                else if (text.substr(i).starts_with("/*")) i = std::min(text.find("*/", i + 2), text.size() - 2) + 1;
            }
            return i;
        };
        size_t at = next(r.end, '(') + 1;
        for (size_t i = 0; i < given.size(); i++) {
            const auto* c = given[i].get_if<dl::Named>();
            const dl::Expr x = c ? dl::Expr(c->value()) : given[i];
            const size_t from = x.visit([&](const auto& e) { return size_t(ends(e)); });
            const auto* v = x.get_if<dl::Var>();
            using Is = OpenProgram::Arg::Is;
            r.args.push_back({c ? a.names[i] : std::string(), !v ? Is::value : v->name() == "_" ? Is::any : v->name() == "null" ? Is::null : Is::value, at,
                              i + 1 < given.size() ? next(from, ',') : close(from, ends(n))});
            at = r.args.back().end + 1;
        }
        st_.open->atoms.push_back(std::move(r));
    }
    // The `)` of an atom that ends before `end`.
    size_t close(size_t from, size_t end) const
    {
        const size_t at = st_.reading()->text->text.rfind(')', end ? end - 1 : 0);
        return at == std::string::npos || at < from ? from : at;
    }

    std::vector<ExprPtr> exprs(const std::optional<dl::List>& l)
    {
        std::vector<ExprPtr> r;
        for (const auto& x: elements<dl::Expr>(l)) r.push_back(expr(x));
        return r;
    }

    ExprPtr expr(const dl::Expr& n)
    {
        if (!n) return st_.variable("_", {});   // not an expression: the grammar's bug
        return n.visit(overloaded{
            [&](const dl::Binop& x) { return st_.functor(x.op(), at(x), {expr(x.lhs()), expr(x.rhs())}); },
            [&](const dl::NegExpr& x) { return st_.negate(at(x), expr(x.value())); },
            [&](const dl::Unop& x) { return st_.functor(x.op(), at(x), {expr(x.value())}); },
            [&](const dl::Functor& x) { return st_.functor(x.name(), at(x), exprs(x.args())); },
            [&](const dl::Var& x) { return st_.variable(x.name(), at(x)); },
            [&](const dl::IntConst& x) { return st_.constant(x.value(), ConstForm::integer, at(x)); },
            [&](const dl::UintConst& x) { return st_.constant(x.value(), ConstForm::unsigned_, at(x)); },
            [&](const dl::FloatConst& x) { return st_.constant(x.value(), ConstForm::float_, at(x)); },
            [&](const dl::StrConst& x) { return st_.constant(x.value(), ConstForm::string, at(x)); },
            [&](const dl::Record& x) { return st_.record(at(x), exprs(x.args())); },
            [&](const dl::Nil& x) { return st_.nil(at(x)); },
            [&](const dl::Ctor& x) { return st_.constructor(x.name(), at(x), exprs(x.args())); },
            [&](const dl::Named& x) { return expr(x.value()); },      // in an atom only, which reads it
            [&](const dl::Fact& x) {
                Atom a = atom(x.value());
                if (!a.names.empty()) st_.add_error(a.loc, std::format("the columns of a fact are by their places: fact {}(..)", a.rel));
                if (x.name() != Program::FACT) {
                    st_.add_error(at(x), std::format("'{}' before '{}': only `fact` can be there; or an operator or a comma is missing", x.name(), a.rel));
                }
                return st_.fact(a.rel, x.op().has_value(), at(x), std::move(a.args));
            },
            [&](const dl::Aggregate& x) {
                std::vector<Literal> lits;
                const bool counts = x.name() == "count" || x.name() == "sum" || x.name() == "mean" || x.name() == "pick";
                counted_ += counts;
                head_ = false;          // what an aggregate reads is read, wherever it stands
                x.body().visit(overloaded{
                    [&](const dl::Atom& a) { lits.push_back(positive(atom(a))); },
                    [&](const dl::Conj& c) {
                        each(c.items(), [&](const dl::Term& t) {
                            t.visit(overloaded{
                                [&](const dl::Disj& d) { lits.push_back(constraint(st_.variable("_", at(d)))); },
                                [&](const auto& l) { lits.push_back(literal(dl::Literal(l))); },
                            });
                        });
                    },
                });
                counted_ -= counts;
                const auto target = x.value();
                std::vector<ExprPtr> by;
                if (const auto word = x.op()) {
                    if (word->empty()) {
                        st_.add_error(at(x), "a pick says by what it draws: `pick w by seed : {...}`");
                    }
                    by = exprs(x.args());
                }
                return st_.aggregate(x.name(), at(x), target ? expr(*target) : ExprPtr{}, std::move(lits), std::move(by));
            },
        });
    }

    static constexpr size_t MaxCompDepth = 64;
    static constexpr size_t MaxCompItems = 1'000'000;

    DatalogState& st_;
    std::vector<DatalogTable>* tables_;   // a view's; null: the program has none
    const DatalogLibrary* library_;
    std::vector<std::unique_ptr<Loaded>> loaded_;
    std::set<std::string, std::less<>> used_;   // texts of the library, loaded
    std::map<size_t, std::pair<size_t, std::string>> renamed_;     // in the clause that is read: where a name is, its length, and what it is in the machine
    std::map<std::string, CompDef, std::less<>> globals_;
    std::vector<std::unique_ptr<Inst>> instances_;
    std::string phase_;
    bool tell_{};                   // the alternatives of the clause that is read have texts of their own
    Ctx ctx_;
    std::vector<const CompDef*> expanding_;     // the components in one another, the innermost last
    size_t made_{};                             // the items of components, once for each time they are read
    bool too_many_{};
    bool head_{};
    int counted_{};                             // the counts, sums and means around what is read
};

}

namespace {

// The parser, the reader, the analysis and the expression trees' destructors
// recurse once a level of nesting: a parenthesis, a prefix operator, and an
// operand of a chain of binary operators (`1+1+...` is a tree as deep as it
// is long). Bounded before the parse (M-R13: 20000 parentheses, prefix
// minuses or 200000 terms overflowed the stack), as SQL's check_nesting().
//
// The same walk writes NameDot over the dots that the lexer would take a directive's name off
// by (`crm.company`, `p(1).types(2).`): a directive's word ends where an identifier would, and
// does not follow a name.
bool name_dot(std::string_view src, size_t dot) noexcept
{
    static constexpr std::string_view words[]{"decl", "type", "input", "output", "printsize", "pragma", "comp",
                                              "init", "override", "phase", "budget", "table", "over", "use"};
    auto ident = [](char c) { return std::isalnum(uint8_t(c)) || c == '_' || c == '?'; };
    const auto rest = src.substr(dot + 1);
    const auto w = std::ranges::find_if(words, [&](std::string_view d) { return rest.starts_with(d); });
    if (w == std::end(words)) return false;
    if (rest.size() > w->size() && ident(rest[w->size()])) return true;
    if (rest.substr(w->size()).starts_with('(')) return true;   // `p(1).comp(2).`: no directive has a '(' there
    if (dot == 0) return false;
    if (src[dot - 1] == '"') return true;   // a quoted name's end
    size_t from = dot;
    while (from > 0 && ident(src[from - 1])) from--;
    return from < dot && !std::isdigit(uint8_t(src[from]));
}

std::optional<DatalogError> scan(std::string& src)
{
    constexpr int MaxNesting = 200;
    constexpr int MaxOperators = 4000;   // in one clause
    int depth = 0, prefix = 0, operators = 0;
    bool operand_next = true;
    const size_t n = src.size();
    size_t line = 1;
    for (size_t i = 0; i < n;) {
        const char c = src[i];
        if (c == '\n') { line++; i++; continue; }
        if (c == '/' && i + 1 < n && src[i + 1] == '/') {
            while (i < n && src[i] != '\n') i++;
            continue;
        }
        if (c == '/' && i + 1 < n && src[i + 1] == '*') {
            i += 2;
            while (i < n && !(src[i] == '*' && i + 1 < n && src[i + 1] == '/')) { line += src[i] == '\n'; i++; }
            i += 2;
            continue;
        }
        if (c == '"') {
            i++;
            while (i < n && src[i] != '"') { if (src[i] == '\\') i++; i++; }
            i++;
            operand_next = false;
            prefix = 0;
            continue;
        }
        if (c == '(' || c == '{' || c == '[') {
            depth++;
            operand_next = true;
        }
        else if (c == ')' || c == '}' || c == ']') {
            depth = std::max(0, depth - 1);
            operand_next = false;
            prefix = 0;
        }
        else if (c == '.' && name_dot(src, i)) {
            src[i] = ProgramText::NameDot;
            operand_next = true;
        }
        else if (c == '.' && (i + 1 >= n || !std::isdigit(static_cast<unsigned char>(src[i + 1])))) {
            operators = 0;      // the end of a clause (not a number's point)
            operand_next = true;
        }
        else if (std::strchr("+-*/%^&|!~<>=", c)) {
            if (operand_next) prefix++;
            else operators++;
            operand_next = true;
        }
        else if (c == ',' || c == ':' || c == ';') {
            operand_next = true;
            prefix = 0;
        }
        else if (!std::isspace(static_cast<unsigned char>(c))) {
            operand_next = false;
            prefix = 0;
        }
        if (depth + prefix > MaxNesting) {
            return DatalogError{{uint32_t(line), 1}, std::format("the program nests deeper than {} levels", MaxNesting), "54001", {}};
        }
        if (operators > MaxOperators) {
            return DatalogError{{uint32_t(line), 1}, std::format("a clause of more than {} operators", MaxOperators), "54001", {}};
        }
        i++;
    }
    return std::nullopt;
}

}

namespace {

// Soufflé runs a program through the C preprocessor: its object-like
// `#define NAME text`, replaced token by token outside strings and comments
// (docs/sql-engine-design.md, 5.2.1). A directive's line becomes empty, so the
// lines keep their numbers. Another directive is an error.
std::expected<ProgramText, DatalogError> preprocess(std::string_view src)
{
    if (src.find('#') == std::string_view::npos) return ProgramText{std::string(src), {}};
    ProgramText r;
    auto refused = [](size_t line, size_t column, std::string what) {
        return std::unexpected(DatalogError{{uint32_t(line), uint32_t(column)}, std::move(what), "0A000", {}});
    };
    std::map<std::string, std::string, std::less<>> defs;
    std::string& out = r.text;
    out.reserve(src.size());
    auto ident_start = [](char c) { return std::isalpha(uint8_t(c)) || c == '_'; };
    auto ident_char = [](char c) { return std::isalnum(uint8_t(c)) || c == '_' || c == '?'; };
    // Macros of macros, each twice in the next: a text without an end.
    constexpr size_t MaxExpanded = 16 << 20, MaxMacros = 200;
    bool too_long = false, too_deep = false;
    // A name's replacement, rescanned (cpp's: a macro inside its own expansion stays).
    std::function<void(std::string_view, std::set<std::string, std::less<>>&, std::string&)> expand =
        [&](std::string_view w, std::set<std::string, std::less<>>& active, std::string& to) {
        auto it = defs.find(w);
        if (it == defs.end() || active.contains(w)) {
            to += w;
            return;
        }
        too_long = too_long || to.size() > src.size() + MaxExpanded;
        too_deep = too_deep || active.size() >= MaxMacros;
        if (too_long || too_deep) return;
        active.emplace(w);
        const std::string_view body = it->second;
        for (size_t i = 0; i < body.size();) {
            if (body[i] == '"') {
                size_t j = i + 1;
                while (j < body.size() && body[j] != '"') j += body[j] == '\\' ? 2 : 1;
                j = std::min(j + 1, body.size());
                to += body.substr(i, j - i);
                i = j;
            }
            else if (ident_start(body[i]) && (i == 0 || !ident_char(body[i - 1]))) {
                size_t j = i;
                while (j < body.size() && ident_char(body[j])) j++;
                expand(body.substr(i, j - i), active, to);
                i = j;
            }
            else {
                to += body[i++];
            }
        }
        active.erase(active.find(w));
    };
    size_t line_no = 0;
    bool in_block = false;
    for (size_t at = 0; at <= src.size();) {
        size_t e = src.find('\n', at);
        if (e == std::string_view::npos) e = src.size();
        std::string_view line = src.substr(at, e - at);
        line_no++;
        size_t k = 0;
        while (k < line.size() && (line[k] == ' ' || line[k] == '\t')) k++;
        if (!in_block && k < line.size() && line[k] == '#') {
            std::string_view d = line.substr(k + 1);
            while (!d.empty() && d[0] == ' ') d.remove_prefix(1);
            if (!d.starts_with("define ")) {
                return refused(line_no, k + 1, "the preprocessor's directive is not supported (only #define NAME text)");
            }
            d.remove_prefix(7);
            while (!d.empty() && d[0] == ' ') d.remove_prefix(1);
            size_t n = 0;
            while (n < d.size() && ident_char(d[n])) n++;
            if (n == 0 || (n < d.size() && d[n] == '(')) {
                return refused(line_no, k + 1, "only an object-like #define NAME text is supported");
            }
            std::string_view body = d.substr(n);
            while (!body.empty() && (body[0] == ' ' || body[0] == '\t')) body.remove_prefix(1);
            defs[std::string(d.substr(0, n))] = std::string(body);
        }
        else {
            // The line's identifiers outside strings and comments replaced.
            r.pieces.push_back({out.size(), at, false});
            for (size_t i = 0; i < line.size();) {
                const char c = line[i];
                if (in_block) {
                    if (c == '*' && i + 1 < line.size() && line[i + 1] == '/') { out += "*/"; i += 2; in_block = false; continue; }
                    out += c; i++; continue;
                }
                if (c == '/' && i + 1 < line.size() && line[i + 1] == '/') { out += line.substr(i); break; }
                if (c == '/' && i + 1 < line.size() && line[i + 1] == '*') { out += "/*"; i += 2; in_block = true; continue; }
                if (c == '"') {
                    size_t j = i + 1;
                    while (j < line.size() && line[j] != '"') j += line[j] == '\\' ? 2 : 1;
                    j = std::min(j + 1, line.size());
                    out += line.substr(i, j - i);
                    i = j;
                    continue;
                }
                if (ident_start(c) && (i == 0 || !ident_char(line[i - 1]))) {
                    size_t j = i;
                    while (j < line.size() && ident_char(line[j])) j++;
                    if (defs.contains(line.substr(i, j - i))) {
                        std::set<std::string, std::less<>> active;
                        r.pieces.push_back({out.size(), at + i, true});
                        expand(line.substr(i, j - i), active, out);
                        if (too_long || too_deep) {
                            return std::unexpected(DatalogError{{uint32_t(line_no), uint32_t(i + 1)}, too_deep ? std::format("macros in one another deeper than {}", MaxMacros)
                                                                : std::format("the program's macros make more than {} MB of text", MaxExpanded >> 20), "54001", {}});
                        }
                        r.pieces.push_back({out.size(), at + j, false});
                    }
                    else out += line.substr(i, j - i);
                    i = j;
                    continue;
                }
                out += c;
                i++;
            }
        }
        if (e < src.size()) {
            r.pieces.push_back({out.size(), e, false});
            out += '\n';
        }
        at = e + 1;
    }
    return r;
}

}

namespace {

// Its first word or sign, after blanks and comments; empty: it has none.
std::string_view first_word(std::string_view t)
{
    const auto word = [](char c) { return std::isalnum(uint8_t(c)) || c == '_' || c == '?' || uint8_t(c) >= 0x80; };
    for (size_t i = 0; i < t.size();) {
        if (std::isspace(uint8_t(t[i]))) {
            i++;
            continue;
        }
        if (t.substr(i).starts_with("//")) {
            i = std::min(t.find('\n', i), t.size());
            continue;
        }
        if (t.substr(i).starts_with("/*")) {
            const size_t end = t.find("*/", i + 2);
            if (end == t.npos) return t.substr(i, 2);
            i = end + 2;
            continue;
        }
        size_t to = i + 1;
        if (t[i] == '"') to = std::min(t.find('"', to), t.size() - 1) + 1;
        else if (word(t[i])) while (to < t.size() && word(t[to])) to++;
        return t.substr(i, std::min<size_t>(to - i, 60));
    }
    return {};
}

std::expected<ProgramText, DatalogError> expanded(std::string_view source)
{
    auto text = preprocess(source);
    if (!text) return text;
    if (auto deep = scan(text->text)) return std::unexpected(std::move(*deep));
    return text;
}

std::expected<Tree, DatalogError> parsed(std::string_view t, const DatalogState& places)
{
    datalog_grammar::DatalogParser p(t);
    auto doc = p.parse_program();
    if (!doc || doc.root().is_null() || !p.at_eof()) {
        std::string_view last = p.furthest_text();       // of what was read
        if (last.empty() || last.data() < t.data() || last.data() >= t.data() + t.size()) last = first_word(t);
        std::string near(last);
        const Loc at = places.loc(last.empty() ? t.find_last_not_of(" \t\r\n") + 1 : size_t(last.data() - t.data()));
        std::ranges::replace(near, ProgramText::NameDot, '.');
        return std::unexpected(DatalogError{at, "syntax error " + (near.empty() ? std::string("at the end") : std::format("near '{}'", near)), "42601", {}});
    }
    return doc;
}

std::expected<Program, DatalogError> read_program(std::string_view source, std::string file, std::vector<DatalogTable>* tables, const Program* known = nullptr,
                                                  const DatalogLibrary* library = nullptr, bool sql_types = false, OpenProgram* open = nullptr)
{
    auto text = expanded(source);
    if (!text) return std::unexpected(std::move(text.error()));
    DatalogState st(source, *text, std::move(file));
    auto tree = parsed(text->text, st);
    if (!tree) return std::unexpected(std::move(tree.error()));
    const auto root = ir::datalog::Program::view(tree->root_object());
    if (!root) return std::unexpected(DatalogError{{}, "the parse is not a program", "XX000", {}});
    st.sql_types = tables != nullptr || sql_types;
    st.known = known;
    st.open = open;
    Reader(st, tables, library).program(*root);
    if (auto err = st.finish()) return std::unexpected(std::move(*err));
    if (open) open->text = std::move(*text);
    return std::move(st.program);
}

}

Expected<Program> parse_datalog(std::string_view source, std::string file, const Program* known, const DatalogLibrary* library, bool sql_types)
{
    auto p = read_program(source, file, nullptr, known, library, sql_types);
    if (p) return std::move(*p);
    const DatalogError& e = p.error();
    if (!e.file.empty()) file = e.file;
    if (!e.loc.line) return make_error(ErrorCode::PARSE_ERROR, "{}: {}", file, e.what);
    return make_error(ErrorCode::PARSE_ERROR, "{}:{}:{}: {}", file, e.loc.line, e.loc.column, e.what);
}

size_t datalog_offset(std::string_view source, Loc loc) noexcept
{
    size_t at = 0;
    for (uint32_t l = 1; l < loc.line; l++) {
        const size_t e = source.find('\n', at);
        if (e == std::string_view::npos) return source.size();
        at = e + 1;
    }
    return std::min(source.size(), at + (loc.column ? loc.column - 1 : 0));
}

DatalogError datalog_error(const Error& analysis)
{
    // "program:line:column: what"; the circuit's have no file.
    std::string text(analysis.message());
    DatalogError r;
    const bool file = text.empty() || !std::isdigit(uint8_t(text[0]));
    size_t at = text.find(':', text.starts_with('{') ? text.find('}') : 0);      // a text of sys_program has any name
    uint32_t n[2]{};
    size_t i = at == std::string::npos || !file ? 0 : at + 1;
    bool placed = at != std::string::npos;
    for (uint32_t& x: n) {
        const size_t from = i;
        while (placed && i < text.size() && std::isdigit(uint8_t(text[i]))) x = x * 10 + uint32_t(text[i++] - '0');
        placed = placed && i > from && i < text.size() && text[i] == ':';
        i++;
    }
    if (placed) {
        r.loc = {n[0], n[1]};
        if (file && text.starts_with(LIBRARY_FILES)) r.file = text.substr(0, at);
        text.erase(0, std::min(text.size(), i + 1));
    }
    r.what = std::move(text);
    auto says = [&](std::string_view w) { return r.what.find(w) != std::string::npos; };
    r.code = says("is not declared") ? "42P01" : says("is not grounded") ? "42P10" : says("through a negation or an aggregate") ? "42P19"
           : says(" here and a ") || says(", not a ") ? "42804" : "42601";
    return r;
}

size_t place_in_statement(std::string_view source, size_t off, size_t at, uint8_t quote) noexcept
{
    if (quote == 2) return at;
    off = std::min(off, source.size());
    return at + off + (quote == 1 ? size_t(std::ranges::count(source.substr(0, off), '\'')) : 0);
}

// A name as .table has it: an identifier in lower case, else SQL's quoted name.
std::string table_word_text(std::string_view name)
{
    // The words of a .table, and those that the lexer has for itself.
    static constexpr std::string_view Words[]{"as", "or", "not", "null", "lor", "lxor", "land", "bor", "bxor", "band", "bshl", "bshr", "bshru", "bnot", "lnot", "match",
                                              "contains", "true", "false", "count", "sum", "min", "max", "mean", "nil"};
    const bool plain = !name.empty() && !std::isdigit(uint8_t(name[0]))
        && std::ranges::all_of(name, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; })
        && !std::ranges::contains(Words, name);
    if (plain) return std::string(name);
    std::string r = "\"";
    for (char c: name) {
        if (c == '"' || c == '\\') r += '\\';
        if (c == '\n') r += "\\n";
        else if (c == '\t') r += "\\t";
        else if (c == '\r') r += "\\r";
        else r += c;
    }
    return r + '"';
}

std::expected<std::string, DatalogError> rename_tables(std::string_view source, std::span<const DatalogTableNames> now)
{
    auto v = parse_datalog_view(source);
    if (!v) return std::unexpected(std::move(v.error()));
    if (v->tables.size() != now.size()) {
        return std::unexpected(DatalogError{{}, std::format("a program of {} tables, given {}", v->tables.size(), now.size()), "XX000", {}});
    }
    struct Edit {
        size_t at, end;
        std::string text;
    };
    std::vector<Edit> edits;
    for (size_t t = 0; t < now.size(); t++) {
        const DatalogTable& was = v->tables[t];
        const DatalogTableNames& is = now[t];
        if (was.columns.size() != is.columns.size()) {
            return std::unexpected(DatalogError{{}, std::format("table '{}' of {} columns, given {}", was.name, was.columns.size(), is.columns.size()), "XX000", {}});
        }
        if (was.schema != is.schema || was.name != is.name) {
            const std::string name = table_word_text(is.name);
            std::string text = (is.schema.empty() ? std::string() : table_word_text(is.schema) + ".") + name;
            if (!was.renamed && is.name != was.rel) text += " as " + was.rel;
            edits.push_back({was.name_at, was.name_end, std::move(text)});
        }
        for (size_t i = 0; i < is.columns.size(); i++) {
            const auto& c = was.columns[i];
            if (c.name == is.columns[i]) continue;
            edits.push_back({c.at, c.end, table_word_text(is.columns[i]) + (c.as.empty() ? " as " + table_word_text(c.name) : std::string())});
        }
    }
    std::ranges::sort(edits, std::greater<>{}, &Edit::at);
    std::string r(source);
    for (const Edit& e: edits) r.replace(e.at, e.end - e.at, e.text);
    return r;
}

std::expected<DatalogView, DatalogError> parse_datalog_view(std::string_view source, const DatalogLibrary* library, bool sides, OpenProgram* open)
{
    DatalogView v;
    auto read = read_program(source, "program", &v.tables, nullptr, library, false, open);
    if (!read) return std::unexpected(std::move(read.error()));
    v.program = std::move(*read);
    Program& p = v.program;
    auto refused = [](Loc at, std::string what, std::string hint, std::string code = "0A000") {
        return std::unexpected(DatalogError{at, std::move(what), std::move(code), std::move(hint)});
    };
    const std::string machine = "A view has no steps: they are a machine's (deem --steps).";
    const std::string files = "A view reads tables by .table, and its rows are those of its .output relation.";
    for (size_t i = 0; i < p.rels.size(); i++) {
        const RelDecl& r = p.rels[i];
        static constexpr std::string_view kinds[]{"", "an event", "a state", "a timer", "an action"};
        if (r.is != RelKind::plain) return refused(r.loc, std::format("relation '{}' of a view is {}", r.name, kinds[size_t(r.is)]), machine);
        const bool table = std::ranges::contains(v.tables, r.name, &DatalogTable::rel);
        if (r.input && !table && !r.loc.text) return refused(r.io.line ? r.io : r.loc, std::format("relation '{}' of a view is read from a file", r.name), files);
        if (table && r.io.line && !r.output && !r.printsize) return refused(r.io, std::format("relation '{}' of a view is read from a file", r.name), files);
        if (r.printsize) return refused(r.io.line ? r.io : r.loc, std::format("the size of relation '{}' is printed by a view", r.name), files);
        if (!r.output) continue;
        const Loc at = r.io.line ? r.io : r.loc;
        if (!r.output_params.empty()) return refused(at, std::format("the output of a view, '{}', has parameters", r.name), files);
        if (v.output >= 0) {
            return refused(at, std::format("a view has one output, and this program has two: '{}' and '{}'", p.rels[size_t(v.output)].name, r.name),
                           "Make a view of each: a view can read another one by .table.", "42P16");
        }
        if (table) {
            return refused(at, std::format("the output of a view, '{}', is a table that it reads", r.name),
                           "Declare a relation by .decl for the view's rows, and a rule that fills it.", "42P16");
        }
        for (const Attr& a: r.attrs) {
            if (!a.record.empty() || a.kind == Kind::unsigned_) {
                return refused(r.loc, std::format("attribute '{}' of the view's output '{}' is {}, for which SQL has no type", a.name, r.name,
                                                  a.record.empty() ? "unsigned" : "a record"),
                               "A view's columns are number, float, symbol, or of an SQL type: boolean, date, time, timestamp, timestamptz, numeric, uuid.", "42P16");
            }
        }
        if (r.attrs.empty()) return refused(r.loc, std::format("the view's output '{}' has no attributes", r.name), {}, "42P16");
        v.output = int(i);
    }
    if (open) {
        const auto lacks = [&](const OpenProgram::Atom& a) { return p.find_rel(a.rel) < 0 && a.rel != "now" && a.rel != "sys_over"; };
        v.open = v.output < 0 || std::ranges::any_of(open->atoms, lacks);
    }
    if (v.output < 0 && !v.open) {
        return refused({}, "the program of a view has no output", "Name the relation that is the view's rows: .output r", "42P16");
    }
    if (!v.open) {
        if (auto e = stray_null(p.rules, [](const Atom&) { return false; })) return std::unexpected(std::move(*e));
    }
    if (!p.budgets.empty()) return refused(p.budgets[0].loc, "a view has no .budget", machine);
    // A clock and changes of relations: a machine's.
    std::optional<DatalogError> bad;
    auto atom = [&](const Atom& a) {
        if (bad) return;
        if (a.change && !(sides && (a.change == 'm' || a.change == 'g'))) bad = DatalogError{a.loc, std::format("'{}{}' in a view's program: {}", ee::sign_text(a.change), a.rel, a.change == 'm' || a.change == 'g' ? "what is possible while a recursion is not finished" : "a relation's change"), "0A000", machine};
        else if (a.rel == "now" && p.find_rel("now") < 0) bad = DatalogError{a.loc, "'now' in a view's program: the time of a step", "0A000", machine};
    };
    std::function<void(const std::vector<Literal>&)> body;
    std::function<void(const ExprPtr&)> expr = [&](const ExprPtr& e) {
        if (!e) return;
        for (const auto& a: e->args) expr(a);
        body(e->body);
    };
    body = [&](const std::vector<Literal>& ls) {
        for (const auto& l: ls) {
            if (l.kind == LitKind::constraint) expr(l.cond);
            else atom(l.atom);
        }
    };
    for (const Rule& r: p.rules) {
        atom(r.head);
        body(r.body);
        if (!bad && !r.phase.empty()) bad = DatalogError{r.loc, std::format("a view has no phases ('{}')", r.phase), "0A000", machine};
        if (bad) return std::unexpected(std::move(*bad));
    }
    if (!p.phases.empty()) return refused(p.phased, std::format("a view has no phases ('{}')", p.phases.back()), machine);
    return v;
}

}
