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

// The program as relations (docs/reeve-design.md, 11.6): the modules of the database, their
// functions, what they call, what of the database their SQL uses. Made from the modules'
// texts and the catalog when they are read.

#include "../analyze/analyze.hpp"
#include "reeve.hpp"
#include "services.hpp"
#include "vm.hpp"

#include <memoria/sql/errors.hpp>

#include <algorithm>
#include <format>
#include <set>

namespace memoria::sql::reeve {

std::optional<SqlType> scalar_type(std::string_view name) noexcept;

namespace {

using Row = std::vector<SessionCell>;

struct Lines {
    std::vector<Pos> begins{0};
    explicit Lines(std::string_view text)
    {
        for (size_t i = 0; i < text.size(); i++) if (text[i] == '\n') begins.push_back(Pos(i + 1));
    }
    int64_t of(Pos at) const { return std::ranges::upper_bound(begins, at) - begins.begin(); }
};

SessionCell or_null(std::string s) { return s.empty() ? SessionCell{} : SessionCell{std::move(s)}; }

// The item that a place is in, the innermost.
const Item* item_at(const Module& m, Pos at)
{
    const Item* r = nullptr;
    for (const auto& i: m.items) {
        if (at >= i.begin && at < i.end && (!r || i.begin >= r->begin)) r = &i;
    }
    return r;
}
SessionCell owner(const Module& m, Pos at)
{
    const Item* i = item_at(m, at);
    return i ? SessionCell{i->name} : SessionCell{};
}

SqlType sql_type_of(const Type& t)
{
    if (t.elem) {
        const SqlType e = sql_type_of(*t.elem);
        return e.id == TypeId::unknown ? e : e.id == TypeId::jsonb || e.id == TypeId::array ? SqlType{TypeId::jsonb} : SqlType::array_of(e);
    }
    return scalar_type(t.name).value_or(SqlType{TypeId::unknown});
}

// The type that a value has at every run, as far as the text tells: a parameter's with a type
// that nothing is assigned to, a field's of such a document, a cast's.
SqlType type_told(const Module& m, const Expr& e)
{
    const Type* t = nullptr;
    auto param = [](const Expr& x) -> const Type* {
        if (x.k != EK::name || x.is != NameKind::var || !x.var || x.var->assigned || !x.var->fn) return nullptr;
        const Fn& f = *x.var->fn;
        for (size_t i = 0; i < f.vars.size() && i < f.params.size(); i++) if (f.vars[i].get() == x.var) return &f.params[i].type;
        return nullptr;
    };
    if (e.k == EK::name) t = param(e);
    else if (e.k == EK::as_) t = &e.type;
    else if (e.k == EK::str) return SqlType{TypeId::text};
    else if (e.k == EK::field) {
        const Type* of = param(*e.a);
        if (!of || of->elem) return SqlType{TypeId::unknown};
        for (const auto& s: m.schemas) {
            if (s.name != of->name) continue;
            for (const auto& f: s.fields) if (f.name == e.text) t = &f.type;
        }
    }
    return t ? sql_type_of(*t) : SqlType{TypeId::unknown};
}

bool sql_function_there(const SessionCatalog& cat, std::string_view n)
{
    static constexpr std::string_view special[] = {"greatest", "least", "nullif"};
    return std::ranges::find(special, n) != std::end(special) || pg_builtin_function_named(n) || !cat.functions(0, n).empty();
}

// Whether an error of a statement bound without its values is one at a run too. Of a value
// whose type nobody told, what follows from the type is not known.
bool certain(const SessionCatalog& cat, const Error& e, bool typed)
{
    const std::string state = sqlstate(e);
    if (typed || state == "42P01" || state == "42703" || state == "3F000") return true;
    if (state != "42883") return false;
    const std::string m = sql_message(e);
    if (!m.starts_with("function ")) return false;
    std::string name = m.substr(9, m.find('(') == std::string::npos ? std::string::npos : m.find('(') - 9);
    name = name.substr(name.rfind('.') + 1);
    return !sql_function_there(cat, name);
}

struct Read {
    const SessionCatalog& cat;
    SessionState& state;
    const Session& session;
    std::vector<std::pair<std::string, FunctionP>> modules;   // name, its text

    Read(const SessionCatalog& c, SessionState& s, const Session& e): cat(c), state(s), session(e)
    {
        for (const auto& f: c.contents().functions) {
            if (f->language == "reeve" && f->name == "module" && f->args.empty()) modules.emplace_back(c.schema_name(f->schema), f);
        }
        std::ranges::sort(modules, {}, &std::pair<std::string, FunctionP>::first);
    }
    std::shared_ptr<const Program> program(const std::string& name) const
    {
        auto p = module_in(cat, state, name);
        return p ? *p : nullptr;
    }

    // ---- reeve_modules, reeve_functions

    static std::string library_names(const Module& m)
    {
        std::string r;
        if (m.library) for (const auto& [name, text]: *m.library) r += (r.empty() ? "" : ", ") + name;
        return r;
    }
    std::vector<Row> module_rows() const
    {
        std::vector<Row> r;
        for (const auto& [name, f]: modules) {
            const auto p = module_in(cat, state, name);
            int64_t functions = 0, tests = 0;
            if (p) {
                for (const auto& i: (*p)->module->items) {
                    functions += i.kind == "fn" || i.kind == "task";
                    tests += i.kind == "test";
                }
            }
            r.push_back({name, f->body, p ? SessionCell{functions} : SessionCell{}, p ? SessionCell{tests} : SessionCell{}, p ? SessionCell{} : SessionCell{sql_message(p.error())}, or_null(p ? library_names(*(*p)->module) : std::string())});
        }
        return r;
    }
    std::vector<Row> function_rows() const
    {
        std::vector<Row> r;
        for (const auto& [name, f]: modules) {
            const auto p = program(name);
            if (!p) continue;
            const Lines lines(p->text);
            for (const auto& i: p->module->items) {
                r.push_back({name, i.name, i.kind, i.pub, i.params < 0 ? SessionCell{} : SessionCell{i.arguments}, or_null(i.result), lines.of(i.begin), lines.of(i.end ? i.end - 1 : 0),
                             p->text.substr(i.begin, i.end - i.begin)});
            }
        }
        return r;
    }

    // ---- reeve_calls

    // What is wrong with a name of another module's.
    std::string wrong(const Reference& x, std::string& kind) const
    {
        if (!std::ranges::contains(modules, x.module, &std::pair<std::string, FunctionP>::first)) return std::format("there is no module `{}`", x.module);
        const auto p = program(x.module);
        if (!p) return std::format("the module `{}` is not right", x.module);
        std::vector<std::string> open;
        for (const auto& i: p->module->items) {
            const bool fits = x.kind == "const" ? i.kind == "const" : x.kind == "schema" ? i.kind == "schema" : i.kind == "fn" || i.kind == "task" || i.kind == "rules";
            if (!fits) continue;
            if (i.pub) open.push_back(i.name);
            if (i.name != x.name) continue;
            kind = i.kind;
            if (!i.pub) return std::format("`{}` is closed in the module `{}`: `pub` before it opens it", x.name, x.module);
            if (x.args >= 0 && i.params >= 0 && x.args != i.params) return std::format("`{}.{}` takes {} argument{}, {} given", x.module, x.name, i.params, i.params == 1 ? "" : "s", x.args);
            return {};
        }
        if (x.name == "test" || x.name == "module") return {};
        const auto near = nearest(x.name, open);
        return std::format("the module `{}` has no `{}`{}", x.module, x.name, near.empty() ? "" : std::format(" (is `{}` meant?)", near));
    }
    std::vector<Row> call_rows() const
    {
        std::vector<Row> r;
        for (const auto& [name, f]: modules) {
            const auto p = program(name);
            if (!p) continue;
            const Lines lines(p->text);
            for (const auto& x: p->module->references) {
                std::string kind = x.kind, problem, called = x.name;
                if (x.kind == "sql") {
                    if (!sql_function_there(cat, x.name)) problem = std::format("there is no function `{}`, neither here nor in SQL", x.name);
                }
                else if (x.kind == "service") {   // SV1, SV2 (docs/reeve-services-design.md)
                    const auto s = cat.server(x.module);
                    // What is called on what a call gave is another call if that is an object.
                    const auto of = s && !x.by.empty() ? called_of(*s, x) : std::nullopt;
                    if (!x.by.empty() && !of) continue;
                    if (of) called = of->substr(x.module.size() + 1) + "." + x.name;
                    if (!s) problem = std::format("there is no service `{}`: CREATE SERVER .. FOREIGN DATA WRAPPER hrpc makes one", x.module);
                    else if (!session.may_use(*s)) problem = std::format("no right to use the service `{}`: GRANT USAGE ON FOREIGN SERVER gives it", x.module);
                    else if (const auto all = call_problems(*s, x); !all.empty()) problem = all[0].hint.empty() ? all[0].what : std::format("{} ({})", all[0].what, all[0].hint);
                }
                else if (!x.module.empty()) problem = wrong(x, kind);
                r.push_back({name, owner(*p->module, x.pos), lines.of(x.pos), x.kind == "sql" ? SessionCell{} : SessionCell{x.module.empty() ? name : x.module}, called, kind, or_null(std::move(problem))});
            }
        }
        return r;
    }

    // ---- reeve_uses

    std::vector<Row> use_rows() const
    {
        std::vector<Row> r;
        for (const auto& [name, f]: modules) {
            if (const auto p = program(name)) uses_of(name, *p, r);
        }
        return r;
    }
    void uses_of(const std::string& name, const Program& p, std::vector<Row>& r) const
    {
        const Module& m = *p.module;
        const Lines lines(p.text);
        struct Problem {
            Pos at;
            std::string text;
            Error error;
        };
        std::vector<Problem> problems;
        std::set<std::string, std::less<>> made;
        auto told = [&](Pos at, const SqlUses& u) {
            for (const auto& x: u.uses) {
                if (x.does == 'm') made.insert(x.relation);
                r.push_back({name, owner(m, at), lines.of(at), std::string(x.does == 'r' ? "read" : x.does == 'w' ? "write" : x.does == 'c' ? "call" : "make"), or_null(x.schema), x.relation, or_null(x.column), {}});
            }
        };
        for (const SqlPiece* s: m.statements) {
            const SqlText t = sql_text_of(*s);
            std::vector<SqlType> types;
            bool typed = true, relation = false;
            for (const auto& c: s->captures) {
                types.push_back(c.relation ? SqlType{TypeId::unknown} : type_told(m, *c.expr));
                relation |= c.relation;
                typed &= c.relation || types.back().id != TypeId::unknown;
            }
            auto u = session.uses_of(t.text, types, relation ? RelationName : std::string_view());
            told(s->begin, u);
            if (!u.error || !certain(cat, *u.error, typed)) continue;
            const int at = sql_position(*u.error);
            problems.push_back({at > 0 ? t.place(size_t(at) - 1) : s->begin, t.text, std::move(*u.error)});
        }
        for (const auto& [at, text]: m.texts) {   // table("orders"), sql_text("select ..")
            auto u = session.uses_of(text, {}, {});
            told(at, u);
            if (u.error && certain(cat, *u.error, !text.contains('$'))) problems.push_back({at, text, std::move(*u.error)});
        }
        for (const auto& x: problems) {
            const std::string message = sql_message(x.error);
            // What the module makes itself is not there before it ran.
            if (sqlstate(x.error) == "42P01" && std::ranges::any_of(made, [&](const auto& n) { return message.contains("\"" + n + "\"") || message.contains("." + n + "\""); })) continue;
            const auto hint = near_hint(cat, x.error, x.text);
            r.push_back({name, owner(m, x.at), lines.of(x.at), {}, {}, {}, {}, message + (hint.empty() ? "" : " (" + hint + ")")});
        }
    }
};

}

std::vector<std::vector<SessionCell>> program_rows(const SessionCatalog& cat, std::unordered_map<const void*, std::shared_ptr<void>>& caches, const Session& session, SessionRelation which)
{
    const Read read(cat, state_of(caches), session);
    switch (which) {
        case SessionRelation::modules: return read.module_rows();
        case SessionRelation::functions: return read.function_rows();
        case SessionRelation::calls: return read.call_rows();
        case SessionRelation::uses: return read.use_rows();
        case SessionRelation::methods: return method_rows(cat, session);
        default: return {};
    }
}

}
