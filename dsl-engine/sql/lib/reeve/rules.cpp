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

#include "rules.hpp"

#include <memoria/ee/analysis.hpp>
#include <memoria/circuit/machine.hpp>
#include <memoria/sql/datalog.hpp>
#include <memoria/sql/errors.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <map>
#include <set>

namespace memoria::sql::reeve {

std::optional<SqlType> scalar_type(std::string_view name) noexcept;

namespace {

bool word_char(char c) noexcept { return std::isalnum(uint8_t(c)) || c == '_'; }

// Words of Datalog that the rules may use as names (4.6).
constexpr std::string_view Free[] = {"contains", "match"};
std::string free_name(std::string_view n) { return std::ranges::find(Free, n) == std::end(Free) ? std::string(n) : std::string(n) + "_"; }

struct Type_ {
    ee::Kind kind{};
    std::string domain;
    bool known{};
    std::string record{};
};
Type_ type_of(const ee::Attr& a) { return {a.kind, a.domain, true, a.record}; }

struct Infer {
    const std::vector<ee::Rule>& rules;
    std::map<std::string, std::vector<Type_>, std::less<>> rels;
    bool changed{};

    using Env = std::map<std::string, Type_, std::less<>>;

    // A field of a fact or a record, whose kind is told by its name.
    static Type_ read(const ee::Expr& e)
    {
        using K = ee::Kind;
        for (const K k: {K::number, K::unsigned_, K::float_, K::symbol}) {
            if (e.text == ee::to_string(k)) return {k, e.domain, true};
        }
        return {};
    }
    void put(Env& env, const std::string& v, const Type_& t)
    {
        if (!t.known) return;
        auto& e = env[v];
        if (!e.known) e = t, changed = true;
    }
    Type_ type(const ee::Expr& e, Env& env)
    {
        using K = ee::Kind;
        auto is = [](K k) { return Type_{k, {}, true}; };
        switch (e.op) {
            case ee::ExprOp::var: {
                auto it = env.find(e.name);
                return it == env.end() ? Type_{} : it->second;
            }
            case ee::ExprOp::constant:
                return is(e.literal_string ? K::symbol : e.literal_float ? K::float_ : e.literal_unsigned ? K::unsigned_ : K::number);
            case ee::ExprOp::aggregate: {
                if (e.name == "count") return is(K::number);
                if (e.name == "mean") return is(K::float_);
                Env in = env;
                for (int i = 0; i < 4; i++) body(e.body, in);
                return e.args.empty() || !e.args[0] ? Type_{} : type(*e.args[0], in);
            }
            case ee::ExprOp::functor: {
                static const std::map<std::string, K, std::less<>> fixed{
                    {"cat", K::symbol}, {"substr", K::symbol}, {"to_string", K::symbol}, {"strlen", K::number}, {"ord", K::number}, {"to_number", K::number},
                    {"to_float", K::float_}, {"to_unsigned", K::unsigned_}, {"autoinc", K::number}, {"bits", K::number}, {"lot", K::number},
                    {"@pack", K::number}, {"path", K::unsigned_}, {"steps", K::symbol}, {"len", K::number}, {"up", K::unsigned_}, {"common", K::unsigned_}};
                if (e.name == "@pack" && ee::Program::is_fact_type(e.text)) return {K::number, {}, true, std::string(ee::Program::FACT)};
                if (e.name == "@rf" && !e.text.empty()) return read(e);
                if (auto it = fixed.find(e.name); it != fixed.end()) return is(it->second);
                std::optional<Type_> first;
                for (const auto& a: e.args) {
                    Type_ t = type(*a, env);
                    if (!t.known) continue;
                    // One time less another is a number.
                    if (first && e.name == "-" && !first->domain.empty() && !t.domain.empty()) return is(K::number);
                    if (!first || (first->domain.empty() && !t.domain.empty())) first = std::move(t);
                }
                return first.value_or(Type_{});
            }
            default: return {};
        }
    }
    void body(const std::vector<ee::Literal>& ls, Env& env)
    {
        for (const auto& l: ls) {
            if (l.kind == ee::LitKind::atom) {
                auto it = rels.find(l.atom.rel);
                if (it == rels.end()) continue;
                for (size_t i = 0; i < l.atom.args.size() && i < it->second.size(); i++) {
                    if (l.atom.args[i]->op == ee::ExprOp::var) put(env, l.atom.args[i]->name, it->second[i]);
                }
            }
            else if (l.kind == ee::LitKind::constraint && l.cond && l.cond->op == ee::ExprOp::functor && l.cond->name == "=" && l.cond->args.size() == 2) {
                const auto &a = *l.cond->args[0], &b = *l.cond->args[1];
                if (a.op == ee::ExprOp::var) put(env, a.name, type(b, env));
                if (b.op == ee::ExprOp::var) put(env, b.name, type(a, env));
            }
        }
    }
    void run()
    {
        do {
            changed = false;
            for (const auto& rule: rules) {
                auto it = rels.find(rule.head.rel);
                if (it == rels.end()) continue;
                Env env;
                const bool was = changed;
                for (int i = 0; i < 4; i++) body(rule.body, env);
                changed = was;
                for (size_t i = 0; i < rule.head.args.size() && i < it->second.size(); i++) {
                    if (it->second[i].known) continue;
                    Type_ t = type(*rule.head.args[i], env);
                    if (t.known) it->second[i] = std::move(t), changed = true;
                }
            }
        } while (changed);
    }
};

std::string type_word(const Type_& t)
{
    if (!t.record.empty()) return t.record;
    if (!t.domain.empty()) return t.domain;
    switch (t.kind) {
        case ee::Kind::float_: return "float";
        case ee::Kind::symbol: return "symbol";
        case ee::Kind::unsigned_: return "unsigned";
        default: return "number";
    }
}

std::string quoted_column(std::string_view n)
{
    std::string r = "\"";
    for (char c: n) {
        if (c == '"' || c == '\\') r += '\\';
        r += c;
    }
    return r + "\"";
}

}

Pos RulesText::place(size_t at) const noexcept
{
    const SqlText::Run* r = &runs[0];
    for (const auto& x: runs) {
        if (x.at <= at) r = &x;
    }
    return r->capture ? r->from : Pos(r->from + (at - r->at));
}

int RulesRead::find(std::string_view name) const noexcept
{
    for (size_t i = 0; i < derived.size(); i++) {
        if (derived[i].name == name) return int(i);
    }
    return -1;
}

RulesText rules_text(const Rules& r, const std::vector<std::string>* literals)
{
    // The words that are names here: a parameter's, or a rule's head's.
    std::set<std::string_view> renamed;
    for (auto w: Free) {
        if (std::ranges::any_of(r.params, [&](const Param& p) { return p.name == w; })) renamed.insert(w);
        bool begins = true;
        for (const auto& part: r.text.parts) {
            for (size_t i = 0; i < part.size();) {
                if (std::isspace(uint8_t(part[i]))) { i++; continue; }
                if (word_char(part[i])) {
                    size_t e = i;
                    while (e < part.size() && word_char(part[e])) e++;
                    if (begins && std::string_view(part).substr(i, e - i) == w) renamed.insert(w);
                    begins = false;
                    i = e;
                    continue;
                }
                begins = part[i] == '.';
                i++;
            }
        }
    }
    // Clause by clause: one with captures gets them from reeve_args.
    struct Piece {
        std::string text;
        Pos from;
        bool capture;
        int no;
    };
    RulesText out;
    std::vector<Piece> clause;
    auto flush = [&](bool ended) {
        std::vector<int> used;
        for (const auto& p: clause) if (p.capture && !literals) used.push_back(p.no);
        std::string args;
        if (!used.empty() && ended) {
            args = "reeve_args(";
            for (size_t i = 0; i < r.text.captures.size(); i++) {
                args += (i ? ", " : "") + (std::ranges::find(used, int(i)) != used.end() ? std::format("reeve_c{}", i) : std::string("_"));
            }
            args += ")";
        }
        auto add = [&](std::string_view t, Pos from, bool capture) {
            out.runs.push_back({uint32_t(out.text.size()), from, capture});
            out.text += t;
        };
        bool in_body = false;
        for (size_t k = 0; k < clause.size(); k++) {
            const auto& p = clause[k];
            if (p.capture) {
                add(p.text, p.from, true);
                continue;
            }
            std::string_view t = p.text;
            size_t from = 0;
            const size_t end = k + 1 == clause.size() && ended && !args.empty() ? t.rfind('.') : t.size();
            if (!args.empty() && !in_body) {
                size_t i = 0;
                bool str = false;
                for (; i + 1 < end; i++) {
                    if (t[i] == '\\' && str) { i++; continue; }
                    if (t[i] == '"') str = !str;
                    if (!str && t[i] == ':' && t[i + 1] == '-') break;
                }
                if (i + 1 < end) {
                    add(t.substr(0, i + 2), p.from, false);
                    add(" " + args + ", (", Pos(p.from + i + 2), true);
                    from = i + 2;
                    in_body = true;
                }
            }
            add(t.substr(from, end - from), Pos(p.from + from), false);
            if (end < t.size()) {
                add(in_body ? ")" : " :- " + args, Pos(p.from + end), true);
                add(t.substr(end), Pos(p.from + end), false);
            }
        }
        clause.clear();
    };
    int depth = 0;
    for (size_t k = 0; k < r.text.parts.size(); k++) {
        const std::string& part = r.text.parts[k];
        std::string cur;
        Pos from = r.text.starts[k];
        auto cut = [&](size_t next) {
            if (!cur.empty()) clause.push_back({std::move(cur), from, false, -1});
            cur.clear();
            from = Pos(r.text.starts[k] + next);
        };
        for (size_t i = 0; i < part.size();) {
            const char c = part[i];
            if (c == '"') {
                size_t e = i + 1;
                while (e < part.size() && part[e] != '"') e += part[e] == '\\' ? 2 : 1;
                e = std::min(part.size(), e + 1);
                cur += part.substr(i, e - i);
                i = e;
                continue;
            }
            if (word_char(c)) {
                size_t e = i;
                while (e < part.size() && word_char(part[e])) e++;
                const auto w = std::string_view(part).substr(i, e - i);
                cur += w;
                i = e;
                if (renamed.contains(w)) {
                    cut(i);
                    clause.back().text += "_";
                }
                continue;
            }
            if (c == '(' || c == '{' || c == '[') depth++;
            if (c == ')' || c == '}' || c == ']') depth--;
            cur += c;
            i++;
            if (c == '.' && depth == 0) {
                const char n = i < part.size() ? part[i] : ' ', p = i >= 2 ? part[i - 2] : ' ';
                const bool directive = (std::isspace(uint8_t(p)) || i < 2) && std::isalpha(uint8_t(n));
                if (!directive && (!word_char(n) || p == ')' || p == '}')) {
                    cut(i);
                    flush(true);
                }
            }
        }
        cut(part.size());
        if (k < r.text.captures.size()) clause.push_back({literals ? (*literals)[k] : std::format("reeve_c{}", k), r.text.captures[k].at, true, int(k)});
    }
    flush(false);
    if (out.runs.empty()) out.runs.push_back({0, r.text.begin, false});
    return out;
}

std::expected<RulesRead, RulesError> read_rules(const Rules& r, const DatalogLibrary* library) { return read_rules(rules_text(r), r.pos, nullptr, library); }

DatalogLibrary library_of(const LibraryTexts& texts)
{
    DatalogLibrary r;
    for (const auto& [name, text]: texts) r.names.push_back(name);
    r.text = [&texts](std::string_view name) {
        const auto it = texts.find(name);
        return it == texts.end() ? std::nullopt : std::optional(it->second);
    };
    return r;
}

Found found(const RulesText& t, std::string_view file, ee::Loc l, Pos otherwise)
{
    if (!file.starts_with(ee::LIBRARY_FILES)) return {l.line ? t.place(datalog_offset(t.text, l)) : otherwise, {}};
    std::string_view name = file.substr(ee::LIBRARY_FILES.size());
    name = name.substr(0, name.rfind('.'));
    static constexpr std::string_view spaces = " \t\r\n";
    Found r{otherwise, std::format(" ({}, line {})", file, l.line)};
    const std::string_view text = t.text;
    const auto after = [&](std::string_view word, size_t at) { return text.find_first_not_of(spaces, at + word.size()); };
    // `.init h = time.Held<text>(hot)`, or else `.use time`.
    for (size_t i = text.find(".init"); i != text.npos; i = text.find(".init", i + 1)) {
        const size_t is = text.find('=', i), begins = is == text.npos ? is : after("=", is);
        if (begins != text.npos && text.substr(begins).starts_with(std::string(name) + ".")) return {t.place(i), std::move(r.in)};
    }
    for (size_t i = text.find(".use"); i != text.npos; i = text.find(".use", i + 1)) {
        const size_t begins = after(".use", i);
        if (begins != text.npos && text.substr(begins).starts_with(name)) return {t.place(i), std::move(r.in)};
    }
    return r;
}

namespace {

// Reeve's names of types, where Datalog has others: what each is there.
constexpr std::pair<std::string_view, std::string_view> Names[]{{"text", "symbol"}, {"int", "number"}, {"bigint", "number"}, {"bool", "boolean"},
                                                                {"instant", "timestamptz"}};      // what `now` gives, for the library's texts
const ee::Program& reeve_types()
{
    static const ee::Program p = [] {
        ee::Program r;
        for (const auto& [name, is]: Names) {
            Type t;
            t.name = name == "instant" ? is : name;
            r.types.emplace(std::string(name), rule_attr(std::string(name), t));
        }
        return r;
    }();
    return p;
}

}

std::expected<RulesRead, RulesError> read_rules(RulesText text, Pos where, const ee::Program* known, const DatalogLibrary* library, const std::string& file)
{
    RulesRead out;
    out.text = std::move(text);
    auto p = parse_datalog(out.text.text, file, known ? known : &reeve_types(), library, true);
    auto place = [&](ee::Loc l) { return found(out.text, out.program.file_of(l), l, where).at; };
    if (!p) {
        const DatalogError e = datalog_error(p.error());
        std::string hint;
        if (e.what.contains("':'") || e.what.contains("'='")) hint = "Datalog compares by `=`, and a rule is `head(..) :- body(..), body(..).`";
        if (e.what.ends_with("there is no such relation")) hint = "a component is given what the actor has or what the rules declare: `.decl name(..)`";
        if (e.what.contains("there is no library here")) hint = "the server has none: the components can be written into the rules";
        const Found at = found(out.text, e.file, e.loc, where);
        return std::unexpected(RulesError{at.at, "rules: " + e.what + at.in, hint});
    }
    out.program = std::move(*p);
    out.machine = !out.program.uses.empty() || ee::needs_steps(out.program);
    // What an actor does is a `do`. An action of a component's is a relation in it, which a rule of the actor's makes one of its own of.
    for (size_t i = 0; known && i < out.program.rels.size(); i++) {
        const auto& d = out.program.rels[i];
        if (d.is != ee::RelKind::action) continue;
        if (!d.name.contains('.')) return std::unexpected(RulesError{place(d.loc), std::format("rules: `{}` is declared as an action, and an actor's are its functions", d.name), std::format("`do {}(..) once {{ .. }}`", d.name)});
        out.program.rels.change(i).is = ee::RelKind::plain;
    }
    // A plain name with no parentheses in a body is a variable there, not an error of the parser's.
    for (const auto& d: out.program.rels) {
        // What a component is given besides its relations, by facts, is `input` in the library.
        if ((d.input && !d.loc.text) || d.output || d.printsize) return std::unexpected(RulesError{place(d.io.line ? d.io : d.loc), std::format("`{}`: rules in a module read no files", d.name), "give the relation as a parameter: `rules name(r: relation) { .. }`"});
        RulesRead::Derived x{d.name, d.name, {}, place(d.loc), true};
        for (const auto& a: d.attrs) x.columns.push_back(a.name);
        out.derived.push_back(std::move(x));
    }
    for (const auto& rule: out.program.rules) {
        const auto& h = rule.head;
        if (h.rel == Over || std::ranges::any_of(out.derived, [&](const auto& d) { return d.rel == h.rel; })) continue;
        std::string name = h.rel;
        for (auto w: Free) if (name == std::string(w) + "_") name = w;
        RulesRead::Derived x{name, h.rel, {}, place(h.loc), false};
        for (size_t i = 0; i < h.args.size(); i++) {
            std::string c = h.args[i]->op == ee::ExprOp::var && !h.args[i]->name.starts_with("reeve_c") ? h.args[i]->name : std::format("c{}", i + 1);
            if (std::ranges::find(x.columns, c) != x.columns.end()) c = std::format("c{}", i + 1);
            x.columns.push_back(std::move(c));
        }
        out.derived.push_back(std::move(x));
    }
    return out;
}

ee::Attr rule_attr(const std::string& name, const Type& t)
{
    const bool null = t.opt || !t.given() || t.name == "any";
    const auto type = t.elem ? std::nullopt : t.name == "actor" ? std::optional(SqlType{TypeId::uuid}) : scalar_type(t.name);
    const auto kind = type && !null ? datalog_kind(type->id) : std::nullopt;
    ee::Attr a;
    a.name = name;
    if (t.fact) {
        a.kind = ee::Kind::number;
        a.record = a.type_name = std::string(ee::Program::FACT);
        return a;
    }
    a.kind = kind.value_or(ee::Kind::symbol);
    a.domain = kind ? std::string(datalog_domain(type->id)) : "=" + (t.given() ? type_text(t) : std::string("any"));
    a.type_name = a.domain.empty() ? std::string(ee::to_string(a.kind)) : a.domain.substr(!kind);
    return a;
}

ee::Program actor_relations(const Module& m, const Actor& a)
{
    ee::Program p;
    p.file = "rules";
    p.types = reeve_types().types;
    const auto declare = [&](std::string name, ee::RelKind is, const std::vector<Param>& cols) {
        ee::RelDecl d;
        d.name = std::move(name);
        d.is = is;
        for (const auto& c: cols) d.attrs.push_back(rule_attr(c.name, c.type));
        return d;
    };
    for (const auto& r: a.rels) {
        if (r.denies) continue;
        auto d = declare(r.name, r.kind == Rel::event ? ee::RelKind::event : r.kind == Rel::state ? ee::RelKind::state : ee::RelKind::timer, r.cols);
        d.open = r.open;
        d.dated = r.dated;
        d.said = r.said;
        std::optional<ee::RelDecl> dates;
        if (d.dated) dates = ee::dates_of(d);
        p.rels.push_back(std::move(d));
        if (dates) p.rels.push_back(std::move(*dates));
    }
    for (const int i: a.fns) {
        const Fn& f = *m.fns[size_t(i)];
        if (f.kind != FnKind::action) continue;
        p.rels.push_back(declare(f.name, ee::RelKind::action, f.params));
        // Its end is told with what the action was given: of a fact the text.
        auto end = declare(f.name + std::string(Unknown), ee::RelKind::event, f.params);
        for (auto& c: end.attrs) {
            if (c.record.empty()) continue;
            c.record.clear();
            c.kind = ee::Kind::symbol;
            c.type_name = "symbol";
        }
        if (f.once) p.rels.push_back(end);
        end.name = f.name + std::string(Failed);
        end.attrs.push_back({"why", ee::Kind::symbol, "symbol", ""});
        p.rels.push_back(std::move(end));
    }
    return p;
}

void check_rules(const Rules& r, const Module& m, const Actor* a, std::vector<Diag>& errors, const DatalogLibrary* library, LibraryTexts& used)
{
    circuit::Machine machine;
    if (a && !machine.declare(actor_relations(m, *a))) return;        // a name that cannot be: told when the actor is made
    auto read = read_rules(rules_text(r), r.pos, a ? &machine.declared() : nullptr, library);
    if (!read) {
        errors.push_back({read.error().at, read.error().what, read.error().hint});
        return;
    }
    for (const auto& [name, text]: read->program.uses) used.emplace(name, text);
    check_relations(*read, r.params, r.pos, machine.declared(), m, a, errors);
}

void check_relations(const RulesRead& read, std::span<const Param> params, Pos pos, const ee::Program& declared, const Module& m, const Actor* a, std::vector<Diag>& errors)
{
    const auto place = [&](ee::Loc l) { return found(read.text, read.program.file_of(l), l, pos).at; };
    std::map<std::string, size_t, std::less<>> known;
    std::vector<std::string> names;
    auto add = [&](const std::string& n, size_t arity) {
        known.emplace(free_name(n), arity);
        names.push_back(n);
    };
    for (const auto& p: params) {
        if (p.type.name == "relation" || !p.type.given()) add(p.name, SIZE_MAX);
    }
    if (a) {
        for (const auto& d: declared.rels) if (!d.hidden) known.emplace(d.name, d.attrs.size());
        for (const auto& x: a->rels) if (!x.denies) names.push_back(x.name);
        for (const int i: a->fns) if (m.fns[size_t(i)]->kind == FnKind::action) names.push_back(m.fns[size_t(i)]->name);
        names.push_back("now");
    }
    known.emplace(Over, 2);           // it comes with a key
    for (const auto& d: read.derived) {
        if (std::ranges::find(params, d.name, &Param::name) != params.end() && !d.declared) {
            errors.push_back({d.at, std::format("`{}` is given to the rules and cannot be derived by them", d.name), "derive a relation of another name"});
        }
        const bool denies = a && std::ranges::any_of(a->rels, [&](const Rel& x) { return x.denies && x.name == d.name; });
        if (!denies) add(d.rel, d.columns.size());
    }
    auto atom = [&](const ee::Atom& x, bool head) {
        std::string_view n = x.rel;
        const bool outcome = a && (n.ends_with(".failed") || n.ends_with(".unknown"));
        if (outcome || n == "reeve_args") return;
        auto it = known.find(n);
        if (it == known.end() && a) {
            const auto of = std::ranges::find_if(a->rels, [&](const Rel& y) { return (y.denies && y.name == n) || (n.starts_with(ee::DATED) && y.name == n.substr(ee::DATED.size())); });
            if (of != a->rels.end() && of->denies) {
                const auto is = n.substr(4);
                errors.push_back({place(x.loc), std::format("rules: `{}` is a table of the handlers", n), std::format("a rule asks by `!{}(..)` and says it by `+!{}(..)`", is, is)});
                return;
            }
            if (of != a->rels.end()) {
                errors.push_back({place(x.loc), std::format("rules: it is not kept since when `{}` has its rows", of->name), of->kind == Rel::state ? std::format("write `state {}(..) dated;`", of->name) : "a state can be `dated`"});
                return;
            }
        }
        if (it == known.end()) {
            const auto near = nearest(n, names);
            errors.push_back({place(x.loc), std::format("rules: there is no relation `{}`", n), near.empty() ? "a relation is a parameter of the rules, or stands at a rule's beginning" : std::format("is `{}` meant?", near)});
        }
        else if (it->second != SIZE_MAX && it->second != x.args.size()) {
            errors.push_back({place(x.loc), std::format("rules: `{}` has {} columns, {} given", n, it->second, x.args.size()), {}});
        }
        if (!a && x.change && (head || (x.change != 'm' && x.change != 'g'))) {
            errors.push_back({place(x.loc), std::format("rules: `{}{}` belongs to an actor", ee::sign_text(x.change), n), head ? "a relation of these rules is derived without `+`" : ""});
        }
    };
    std::function<void(const std::vector<ee::Literal>&)> body;
    std::function<void(const ee::ExprPtr&)> expr = [&](const ee::ExprPtr& e) {
        if (!e) return;
        for (const auto& x: e->args) expr(x);
        body(e->body);
    };
    body = [&](const std::vector<ee::Literal>& ls) {
        for (const auto& l: ls) {
            if (l.kind == ee::LitKind::constraint) expr(l.cond);
            else atom(l.atom, false);
        }
    };
    if (!a && !read.program.budgets.empty()) errors.push_back({place(read.program.budgets[0].loc), "rules: `.budget` belongs to an actor", "these rules run till they are done"});
    for (const auto& d: read.program.rels) {
        static constexpr std::string_view kinds[]{"", "an event", "a state", "a timer", "an action"};
        if (!a && d.is != ee::RelKind::plain) errors.push_back({place(d.loc), std::format("rules: `{}` is {}, which belongs to an actor", d.name, kinds[size_t(d.is)]), "these rules run once, over what they are given"});
    }
    if (!a && !read.program.phases.empty()) errors.push_back({pos, "rules: `.phase` belongs to an actor", {}});
    for (const auto& rule: read.program.rules) {
        if (a) {
            // The head: a wish for a state or a timer, an action, or a relation of the rules' own.
            const auto& h = rule.head;
            const auto rel = std::ranges::find(a->rels, h.rel, &Rel::name);
            if (rel != a->rels.end() && !rel->denies && !h.change) {
                errors.push_back({place(h.loc), rel->kind == Rel::event ? std::format("rules: `{}` is an event and is not derived", h.rel) : std::format("rules: `{}` is a {}: write `+{}(..)`", h.rel, rel->kind == Rel::state ? "state" : "timer", h.rel), {}});
            }
        }
        atom(rule.head, true);
        body(rule.body);
    }
}

std::expected<std::vector<ee::RelDecl>, RulesError> derived_relations(const RulesRead& r, std::span<const ee::RelDecl> known)
{
    Infer in{r.program.rules, {}, false};
    const auto types_of = [&](const ee::RelDecl& d) {
        std::vector<Type_> ts;
        for (const auto& a: d.attrs) ts.push_back(type_of(a));
        in.rels[d.name] = std::move(ts);
    };
    for (const auto& d: r.derived) in.rels.emplace(d.rel, std::vector<Type_>(d.columns.size()));
    for (const auto& d: r.program.rels) types_of(d);
    for (const auto& d: known) types_of(d);
    in.run();
    std::vector<ee::RelDecl> out;
    for (const auto& d: r.derived) {
        if (d.declared || std::ranges::any_of(known, [&](const auto& k) { return k.name == d.rel; })) continue;
        ee::RelDecl x;
        x.name = d.rel;
        const auto& ts = in.rels[d.rel];
        for (size_t i = 0; i < ts.size(); i++) {
            if (!ts[i].known) return std::unexpected(RulesError{d.at, std::format("the type of column {} of `{}` does not follow from the rules", i + 1, d.name), std::format("declare it: `.decl {}(..: number, ..: symbol)`", d.name)});
            ee::Attr a;
            a.name = std::format("c{}", i + 1);
            a.kind = ts[i].kind;
            a.domain = ts[i].domain;
            a.record = ts[i].record;
            a.type_name = type_word(ts[i]);
            x.attrs.push_back(std::move(a));
        }
        out.push_back(std::move(x));
    }
    return out;
}

std::expected<std::string, RulesError> rules_program(const RulesRead& r, std::span<const RulesTable> tables, std::span<const SqlType> args, size_t want)
{
    Infer in{r.program.rules, {}, false};
    std::string text;
    std::set<std::string_view> named;
    const auto names = [&](const std::vector<ee::Attr>& attrs) { for (const auto& a: attrs) named.insert(a.type_name); };
    for (const auto& d: r.program.rels) names(d.attrs);
    for (const auto& [name, fields]: r.program.records) names(fields);
    for (const auto& [name, a]: r.program.types) named.insert(a.type_name);
    for (const auto& [name, is]: Names) if (named.contains(name) && !r.program.types.contains(name)) text += std::format(".type {} <: {}\n", name, is);
    auto add_table = [&](const std::string& from, const std::string& name, const std::vector<std::string>& cols, std::span<const SqlType> types) -> std::optional<RulesError> {
        std::vector<Type_> ts;
        text += ".table reeve_in_" + from + " as " + name + "(";   // a name of its own: a CTE hides a table
        for (size_t i = 0; i < cols.size(); i++) {
            const auto k = datalog_kind(types[i].id);
            if (!k) return RulesError{0, std::format("the column `{}` of `{}` is of a type that rules do not know", cols[i], name), "cast it in the query that is given to them"};
            ts.push_back({*k, std::string(datalog_domain(types[i].id)), true});
            text += (i ? ", " : "") + quoted_column(cols[i]) + std::format(" as c{} not null", i + 1);
        }
        text += ")\n";
        in.rels[name] = std::move(ts);
        return std::nullopt;
    };
    for (size_t i = 0; i < tables.size(); i++) {
        const auto& t = tables[i];
        if (auto e = add_table(std::to_string(i + 1), free_name(t.name), t.columns, t.types)) return std::unexpected(std::move(*e));
    }
    if (!args.empty()) {
        std::vector<std::string> cols;
        for (size_t i = 0; i < args.size(); i++) cols.push_back(std::format("c{}", i));
        if (auto e = add_table("args", "reeve_args", cols, args)) return std::unexpected(std::move(*e));
    }
    auto place = [&](ee::Loc l) { return r.text.place(datalog_offset(r.text.text, l)); };
    // Arguments by position: a table's columns are counted.
    std::optional<RulesError> bad;
    auto check = [&](const ee::Atom& a) {
        for (const auto& t: tables) {
            if (!bad && free_name(t.name) == a.rel && t.columns.size() != a.args.size()) {
                std::string cols;
                for (const auto& c: t.columns) cols += (cols.empty() ? "" : ", ") + c;
                bad = RulesError{place(a.loc), std::format("`{}` has {} columns ({}), {} given", t.name, t.columns.size(), cols, a.args.size()), "give the rules a query with the columns they need"};
            }
        }
    };
    std::function<void(const std::vector<ee::Literal>&)> body;
    std::function<void(const ee::ExprPtr&)> expr = [&](const ee::ExprPtr& e) {
        if (!e) return;
        for (const auto& x: e->args) expr(x);
        body(e->body);
    };
    body = [&](const std::vector<ee::Literal>& ls) {
        for (const auto& l: ls) {
            if (l.kind == ee::LitKind::constraint) expr(l.cond);
            else check(l.atom);
        }
    };
    for (const auto& rule: r.program.rules) body(rule.body);
    if (bad) return std::unexpected(std::move(*bad));
    for (const auto& d: r.derived) {
        if (!d.declared) in.rels.emplace(d.rel, std::vector<Type_>(d.columns.size()));
    }
    for (const auto& d: r.program.rels) {
        std::vector<Type_> ts;
        for (const auto& a: d.attrs) ts.push_back(type_of(a));
        in.rels[d.name] = std::move(ts);
    }
    in.rels[Over] = {{ee::Kind::symbol, {}, true}, {ee::Kind::symbol, {}, true}};
    in.run();
    for (const auto& d: r.derived) {
        if (d.declared) continue;
        const auto& ts = in.rels[d.rel];
        text += ".decl " + d.rel + "(";
        for (size_t i = 0; i < ts.size(); i++) {
            if (!ts[i].known) return std::unexpected(RulesError{d.at, std::format("the type of column {} of `{}` does not follow from the rules", i + 1, d.name), std::format("declare it: `.decl {}(..: number, ..: symbol)`", d.name)});
            text += std::format("{}c{}: {}", i ? ", " : "", i + 1, type_word(ts[i]));
        }
        text += ")\n";
    }
    const auto& of = r.derived[want];
    if (std::ranges::any_of(in.rels[of.rel], [](const Type_& t) { return !t.record.empty(); })) {
        return std::unexpected(RulesError{of.at, std::format("`{}` is of records or facts, and SQL has no type for them", of.name), "derive a relation of their columns"});
    }
    text += ".output " + of.rel + "\n";
    return text + r.text.text;
}

}
