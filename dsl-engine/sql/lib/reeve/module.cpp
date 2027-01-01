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

// A module in the catalog (reeve.hpp): its definition, its functions' calls from SQL, its tests.

#include "reeve.hpp"

#include "actor_server.hpp"
#include "actor_world.hpp"
#include "rules.hpp"
#include "trace.hpp"
#include "vm.hpp"

#include "../analyze/analyze.hpp"

#include <memoria/sql/errors.hpp>

#include <algorithm>
#include <format>
#include <set>

namespace memoria::sql::reeve {

std::optional<SqlType> scalar_type(std::string_view name) noexcept;

Unexpected told(std::string_view text, const std::vector<Diag>& errors)
{
    std::string detail;
    for (const auto& e: errors) {
        const auto [line, column] = line_column(text, e.pos);
        detail += std::format("{}line {}:{}: {}{}", detail.empty() ? "" : "\n", line, column, e.what, e.hint.empty() ? "" : " (" + e.hint + ")");
    }
    const auto [line, column] = line_column(text, errors[0].pos);
    auto e = sql_error_detail_hint("42601", std::format("line {}:{}: {}{}", line, column, errors[0].what, errors.size() > 1 ? std::format(" (and {} more)", errors.size() - 1) : ""),
                                   errors.size() > 1 ? detail : std::string(), errors[0].hint);
    return Unexpected(with_position(std::move(e.error()), errors[0].pos));
}

namespace {

// A parameter's type in SQL: a document is a jsonb, and what no client can give is none.
std::optional<std::string> sql_type(const Type& t)
{
    if (t.elem) {
        const auto e = sql_type(*t.elem);
        if (!e) return std::nullopt;
        return *e == "jsonb" || e->ends_with("[]") ? std::string("jsonb") : *e + "[]";
    }
    if (t.name == "relation" || t.name == "fn") return std::nullopt;
    if (t.name == "actor") return "uuid";
    if (auto s = scalar_type(t.name)) return sql_type_name(*s);
    return "jsonb";
}

FunctionP source_of(const SessionCatalog& c, std::string_view name)
{
    const auto oid = c.schema_oid(name);
    if (!oid) return {};
    for (const auto& f: c.functions(*oid, "module")) {
        if (f->language == "reeve" && f->args.empty()) return f;
    }
    return {};
}

FunctionP library_in(const SessionCatalog& c, uint64_t schema)
{
    for (const auto& f: c.functions(schema, "library")) if (is_library(*f)) return f;
    return {};
}
std::shared_ptr<const LibraryTexts> texts_in(const Function& f)
{
    auto r = std::make_shared<LibraryTexts>();
    if (const auto v = from_json(f.body); v && v->is(VT::doc)) {
        const auto& d = v->as<DocO>();
        for (size_t i = 0; i < d.v.size(); i++) if (d.v[i].is(VT::text)) r->emplace(d.shape->names[i], d.v[i].text());
    }
    return r;
}

Expected<void> run_sql(Ctx& ctx, const std::string& text)
{
    LOGOS_TRY(auto s, ctx.session->nested_prepare(text));
    LOGOS_TRY(auto r, ctx.session->nested_run(*s, nullptr, {}, {}, ctx, 0));
    (void)r;
    return {};
}

// The SQL's error, and what it did undone.
Expected<void> tried(Ctx& ctx, const std::string& text)
{
    LOGOS_TRY(const uint64_t sub, ctx.session->sub_begin());
    auto r = run_sql(ctx, text);
    LOGOS_TRY_VOID(ctx.session->sub_end(sub, !r));
    return r;
}

std::string in_quotes(std::string_view s) { return "\"" + [&] { std::string r; for (char c: s) r += c == '"' ? std::string("\"\"") : std::string(1, c); return r; }() + "\""; }

// The views of an actor's `pub state`s, by their names; and those that are there.
struct StateView {
    std::string name, query;
};
Expected<std::vector<StateView>> state_views(Ctx& ctx, const std::string& module)
{
    std::vector<StateView> r;
    LOGOS_TRY(auto p, module_named(ctx, module));
    for (size_t i = 0; i < p->module->actors.size(); i++) {
        const Actor& a = p->module->actors[i];
        Run run(ctx);
        LOGOS_TRY(const auto kind, make_kind(run, p, int(i)));    // its rules' errors are the module's
        for (const auto& s: kind->relations) {
            if (s.is != Rel::state || !s.rel->pub) continue;
            const bool taken = std::ranges::any_of(s.columns, [](const auto& c) { return c.name == "actor"; });
            std::string cols = taken ? "actor_id uuid" : "actor uuid";
            for (const auto& c: s.columns) cols += ", " + in_quotes(c.name) + " " + sql_type_name(c.type);
            r.push_back({a.name + "_" + s.name(), std::format("select * from reeve_state('{}.{}.{}') as x({})", module, a.name, s.name(), cols)});
        }
    }
    return r;
}
// The actors that there are of the module's name must have a place in it for what they have, by the versions that they run: the last one, an
// earlier one where a later one did not go, or that of a module that was dropped (docs/reeve-actors-design.md, 9). `followed`: none is on its way
// from one to another; else what the last one has counts too, since they will have it.
Expected<std::vector<Diag>> lost(Ctx& ctx, ActorServer& host, const Program& p, bool followed)
{
    std::vector<Diag> errors;
    LOGOS_TRY(auto types, host.types(ctx, followed));
    if (!followed) {
        for (const auto& [kind, type]: host.told()) {
            const auto it = types.lower_bound(kind + "@");
            if (!type.empty() && it != types.end() && actors::kind_of(it->first) == kind) types.try_emplace(type);
        }
    }
    const auto& all = p.module->actors;
    for (const auto& [type, n]: types) {
        const auto kind = actors::kind_of(type);
        const size_t dot = kind.rfind('.');
        if (kind.substr(0, dot) != p.module->name) continue;
        const auto a = std::ranges::find(all, kind.substr(dot + 1), &Actor::name);
        if (a == all.end()) continue;         // they stay what they are
        Run run(ctx);
        const auto was = host.kind(run, type);
        if (!was) continue;                   // they are told when they go over
        LOGOS_TRY(const auto now, make_kind(run, p.shared_from_this(), int(a - all.begin())));
        for (size_t i = 0; i < (*was)->relations.size(); i++) {
            const auto& r = (*was)->relations[i];
            if (r.is == Rel::event || fit(**was, i, *now) || now->upgrades(r.name())) continue;
            errors.push_back({a->pos, std::format("{} of `{}` {} a {} `{}` that has no place in this version", n == 1 ? "an actor" : std::format("{} actors", n), kind, n == 1 ? "has" : "have",
                                                  r.is == Rel::state ? "state" : "timer", r.name()),
                              std::format("write `on upgrade({}) {{ .. }}`, which gets its rows, or keep it: a new column that may be null does no harm", r.name())});
        }
    }
    return errors;
}
Expected<void> nothing_lost(Ctx& ctx, const std::string& module)
{
    LOGOS_TRY(const auto host, host_if_any(*ctx.session));
    if (!host) return {};
    LOGOS_TRY(const auto p, module_named(ctx, module));
    LOGOS_TRY(auto errors, lost(ctx, *host, *p, false));
    if (errors.empty()) return {};
    LOGOS_TRY(errors, lost(ctx, *host, *p, true));
    if (errors.empty()) return {};
    auto e = told(p->text, errors);
    return Unexpected(with_position(std::move(sql_error_detail_hint("55000", sql_message(e.error()), sql_detail(e.error()), sql_hint(e.error())).error()), errors[0].pos));
}

// What tells them from a user's own.
constexpr std::string_view StateMark = "reeve_state(", EventMark = "'a message' = 'to an actor'";
std::vector<std::string> views_there(const SessionCatalog& cat, uint64_t schema, std::string_view mark)
{
    std::vector<std::string> r;
    for (const auto* v: cat.contents().views) if (v->schema == schema && v->sql.contains(mark)) r.push_back(v->name);
    return r;
}

// A text in dollar quotes of a tag that it does not have.
std::string dollars(std::string_view s)
{
    std::string tag = "$reeve$";
    for (int i = 1; s.find(tag) != std::string_view::npos; i++) tag = std::format("$reeve{}$", i);
    return tag + std::string(s) + tag;
}

}

Expected<std::string> module_with(const SessionCatalog& c, std::string_view name, std::string_view piece)
{
    const auto f = source_of(c, name);
    if (!f) return fail("3F000", std::format("there is no module `{}`", name), "CREATE MODULE makes one");
    std::vector<Diag> errors;
    auto r = with_items(f->body, piece, errors);
    if (!errors.empty()) return told(piece, errors);
    return r;
}

bool is_library(const Function& f) noexcept { return f.language == "reeve" && f.name == "library" && f.inputs().empty() && f.body.starts_with('{'); }
std::shared_ptr<const LibraryTexts> library_kept(const SessionCatalog& c, uint64_t schema)
{
    const auto f = library_in(c, schema);
    return f ? texts_in(*f) : nullptr;
}

bool is_module(const SessionCatalog& c, std::string_view name) { return source_of(c, name) != nullptr; }

Expected<void> settings_fit(const Function& f)
{
    if (f.kind != 'p' || !has_settings(f)) return {};
    return fail("2D000", std::format("the task `{}` has {}, and a task commits, which ends them", f.name, f.definer ? "its owner's rights (SECURITY DEFINER)" : "settings of its own (SET)"),
                f.definer ? "ALTER PROCEDURE .. SECURITY INVOKER; a function that the task calls may be SECURITY DEFINER" : "ALTER PROCEDURE .. RESET ALL; the task can `sql set ..` itself");
}

Expected<std::shared_ptr<const Program>> module_named(Ctx& ctx, std::string_view name)
{
    return module_in(ctx.st->catalog(), state_of(*ctx.session), name);
}
Expected<std::shared_ptr<const Program>> module_in(const SessionCatalog& cat, SessionState& st, std::string_view name)
{
    if (st.given) {
        if (const auto g = st.given->find(name); g != st.given->end()) return g->second;
    }
    const auto f = source_of(cat, name);
    if (!f) return fail("3F000", std::format("there is no module `{}`", name), "CREATE MODULE makes one");
    const FunctionP library = library_in(cat, f->schema);
    auto it = st.modules.find(name);
    if (it != st.modules.end()) {
        if (it->second.source.lock() == f && it->second.library == library) return it->second.program;
        if (it->second.program->text == f->body && (library ? library->body : "") == (it->second.library ? it->second.library->body : "")) {
            it->second.source = f;
            it->second.library = library;
            return it->second.program;
        }
    }
    const auto texts = library ? texts_in(*library) : std::make_shared<const LibraryTexts>();
    const DatalogLibrary kept = library_of(*texts);
    auto parsed = parse_module(f->body, &kept);
    if (!parsed.module) {
        const auto e = told(f->body, parsed.errors);
        return sql_error_detail_hint("42601", std::format("module {}: {}", name, sql_message(e.error())), sql_detail(e.error()), sql_hint(e.error()));
    }
    auto p = compile(parsed.module, f->body);
    st.modules[std::string(name)] = {f, library, p};
    return p;
}

Expected<Definition> define(std::string_view text, const DatalogLibrary* library)
{
    auto parsed = parse_module(text, library);
    if (!parsed.module) return told(text, parsed.errors);
    const Module& m = *parsed.module;
    Definition d;
    d.name = m.name;
    d.module = parsed.module;
    d.fns.push_back({"module", 'f', "", "text", ""});
    d.fns.push_back({"test", 'f', "", "table(test text, ok boolean, error jsonb)", ""});
    if (m.library) {                          // the texts as they are now, whatever the server has later
        std::string body;
        for (const auto& [name, of]: *m.library) body += (body.empty() ? "{" : ", ") + json_text(name) + ": " + json_text(of);
        d.fns.push_back({"library", 'f', "", "table(name text, text text)", "", body + "}"});
    }
    // False: a parameter is a relation, and other modules alone can give one.
    const auto add = [](Definition::Fn& x, const std::string& name, const Type& type) {
        const auto t = sql_type(type);
        if (!t) return false;
        x.args += (x.args.empty() ? "" : ", ") + in_quotes(name) + " " + *t;
        x.types += (x.types.empty() ? "" : ", ") + *t;
        return true;
    };
    const auto returned = [&](const Type& ret) {
        if (!ret.given()) return std::string("jsonb");
        const Schema* s = nullptr;
        const Type& t = ret.elem ? *ret.elem : ret;
        for (const auto& q: m.schemas) if (q.name == t.name) s = &q;
        if (!ret.elem || !s || s->open) return sql_type(ret).value_or("jsonb");
        std::string r = "table(";             // -> [Item]: rows
        for (size_t i = 0; i < s->fields.size(); i++) r += (i ? ", " : "") + in_quotes(s->fields[i].name) + " " + sql_type(s->fields[i].type).value_or("jsonb");
        return r + ")";
    };
    std::vector<Diag> errors;
    const auto put = [&](Definition::Fn x, Pos at) {
        const bool twice = std::ranges::any_of(d.fns, [&](const auto& y) { return y.name == x.name && !(x.body.empty() && y.body.empty()); });
        if (twice) {
            errors.push_back({at, std::format("SQL would know two things as `{}.{}`", m.name, x.name),
                              m.library && x.name == "library" ? "it has the texts of Deem's library that the rules use: rename the function" : "a function's name here is `actor_name`: rename one of them"});
        }
        d.fns.push_back(std::move(x));
    };
    for (const auto& f: m.fns) {
        if (!f->pub || f->actor >= 0 || (f->kind != FnKind::fn && f->kind != FnKind::task)) continue;
        Definition::Fn x{f->name, f->kind == FnKind::task ? 'p' : 'f', {}, returned(f->ret), {}};
        if (std::ranges::all_of(f->params, [&](const Param& p) { return add(x, p.name, p.type); })) put(std::move(x), f->pos);
    }
    for (const auto& a: m.actors) {
        const auto one = [&](const std::string& what, std::string returns) { return Definition::Fn{a.name + "_" + what, 'f', {}, std::move(returns), {}, a.name + "." + what}; };
        const auto of = [&](Definition::Fn& x, const std::vector<Param>& ps) {
            const bool taken = std::ranges::any_of(ps, [](const Param& p) { return p.name == "actor"; });
            Type self;
            self.name = "actor";
            add(x, taken ? "actor_id" : "actor", self);
            return std::ranges::all_of(ps, [&](const Param& p) { return add(x, p.name, p.type); });
        };
        if (a.pub) {
            auto x = one("new", "uuid");
            const auto h = std::ranges::find_if(a.handlers, [](const auto& h) { return h->event == "new"; });
            if (h == a.handlers.end() || std::ranges::all_of((*h)->params, [&](const Param& p) { return add(x, p.name, p.type); })) put(std::move(x), a.pos);
        }
        for (const auto& r: a.rels) {
            if (!r.pub || r.kind != Rel::event) continue;
            auto x = one(r.name, "void");
            if (!of(x, r.cols)) continue;
            put(x, r.pos);
            Definition::Event e{x.name, {}};
            const bool taken = std::ranges::any_of(r.cols, [](const Param& p) { return p.name == "actor"; });
            e.cols.emplace_back(taken ? "actor_id" : "actor", "uuid");
            for (const auto& c: r.cols) e.cols.emplace_back(c.name, *sql_type(c.type));
            d.events.push_back(std::move(e));
        }
        for (const int i: a.fns) {
            const Fn& f = *m.fns[size_t(i)];
            if (!f.pub || f.kind != FnKind::fn) continue;
            auto x = one(f.name, returned(f.ret));
            if (of(x, f.params)) put(std::move(x), f.pos);
        }
    }
    if (!errors.empty()) return told(text, errors);
    for (const auto& u: m.uses) {
        if (u.service) d.services.push_back(u.name);
        else d.uses.emplace_back(u.name, u.pos);
    }
    for (const auto& [n, at]: m.sql_functions) d.sql_functions.emplace_back(n, at);
    return d;
}

Expected<void> define_module(const Definition& d, std::string_view text, bool or_replace, bool check, Ctx& ctx)
{
    auto cat = [&]() -> const SessionCatalog& { return ctx.st->catalog(); };
    const bool there = is_module(cat(), d.name);
    if (there && !or_replace) return fail("42723", std::format("the module `{}` exists already", d.name), "CREATE OR REPLACE MODULE changes it");
    // What it names: other modules, SQL's functions.
    std::vector<Diag> errors;
    for (const auto& [n, at]: d.uses) {
        if (n != d.name && !is_module(cat(), n)) errors.push_back({at, std::format("there is no module `{}`", n), "CREATE MODULE it first"});
    }
    static constexpr std::string_view special[] = {"greatest", "least", "nullif"};
    for (const auto& [n, at]: d.sql_functions) {
        if (std::ranges::find(special, n) != std::end(special) || pg_builtin_function_named(n) || !cat().functions(0, n).empty()) continue;
        errors.push_back({at, std::format("there is no function `{}`, neither here nor in SQL", n), "a module's function is `fn`, a field's value is `d.name`"});
    }
    for (const auto& t: d.module->rule_tables) {
        if (!check) break;
        if (cat().resolve(t.schema, t.name).empty()) {
            errors.push_back({t.at, t.what, t.hint});
            continue;
        }
        TextPool pool;
        std::vector<SqlType> none;
        Binder b(*ctx.st, pool, none);
        LOGOS_TRY(const auto reads, b.whole_program(t.program, nullptr, false));
        if (!reads) errors.push_back({t.at, "rules: " + reads.error().what, reads.error().hint});
    }
    if (!errors.empty()) return told(text, errors);
    const std::string schema = in_quotes(d.name);
    if (!cat().schema_oid(d.name)) { LOGOS_TRY_VOID(run_sql(ctx, "create schema " + schema)); }
    // The functions that were the module's and are no more.
    const uint64_t oid = cat().schema_oid(d.name).value_or(0);
    auto identity = [](const Function& f) {
        std::string r;
        for (const auto* a: f.inputs()) r += (r.empty() ? "" : ", ") + a->type_name;
        return r;
    };
    for (const auto& f: cat().functions(oid, "")) {
        if (f->language != "reeve") continue;
        const auto types = identity(*f);
        if (std::ranges::any_of(d.fns, [&](const auto& x) { return x.name == f->name && x.kind == f->kind && x.types == types; })) continue;
        LOGOS_TRY_VOID(run_sql(ctx, std::format("drop {} {}.{}({})", f->kind == 'p' ? "procedure" : "function", schema, in_quotes(f->name), types)));
    }
    for (const auto& x: d.fns) {
        const char* kind = x.kind == 'p' ? "procedure" : "function";
        const std::string make = std::format("create or replace {} {}.{}({}){} language reeve as {}", kind, schema, in_quotes(x.name), x.args,
                                             x.kind == 'p' ? std::string() : " returns " + x.returns, dollars(x.name == "module" ? text : std::string_view(x.body.empty() ? x.name : x.body)));
        auto r = tried(ctx, make);
        if (!r && sqlstate(r.error()) == "42P13") {   // another result, other names: made anew
            LOGOS_TRY_VOID(run_sql(ctx, std::format("drop {} {}.{}({})", kind, schema, in_quotes(x.name), x.types)));
            r = run_sql(ctx, make);
        }
        if (!r) return r;
    }
    const auto had = views_there(cat(), oid, EventMark);
    for (const auto& v: had) {
        if (std::ranges::any_of(d.events, [&](const auto& e) { return e.name == v; })) continue;
        LOGOS_TRY_VOID(run_sql(ctx, std::format("drop view {}.{}", schema, in_quotes(v))));
        LOGOS_TRY_VOID(run_sql(ctx, std::format("drop function if exists {}.{}()", schema, in_quotes(v + "_insert"))));
    }
    for (const auto& e: d.events) {
        const std::string name = schema + "." + in_quotes(e.name), insert = schema + "." + in_quotes(e.name + "_insert");
        std::string cols, args;
        for (const auto& [n, t]: e.cols) {
            cols += (cols.empty() ? "" : ", ") + std::format("null::{} as {}", t, in_quotes(n));
            args += (args.empty() ? "new." : ", new.") + in_quotes(n);
        }
        LOGOS_TRY_VOID(run_sql(ctx, std::format("create or replace function {}() returns trigger language plpgsql as {}", insert, dollars(std::format("begin perform {}({}); return new; end", name, args)))));
        const std::string query = std::format("select {} where {}", cols, EventMark);
        if (tried(ctx, std::format("create or replace view {} as {}", name, query))) {
            if (std::ranges::contains(had, e.name)) { LOGOS_TRY_VOID(run_sql(ctx, std::format("drop trigger if exists send on {}", name))); }
        }
        else {
            LOGOS_TRY_VOID(run_sql(ctx, std::format("drop view if exists {}", name)));      // other columns
            LOGOS_TRY_VOID(run_sql(ctx, std::format("create view {} as {}", name, query)));
        }
        LOGOS_TRY_VOID(run_sql(ctx, std::format("create trigger send instead of insert on {} for each row execute function {}()", name, insert)));
    }
    LOGOS_TRY(const auto views, state_views(ctx, d.name));
    LOGOS_TRY_VOID(nothing_lost(ctx, d.name));
    for (const auto& v: views_there(cat(), oid, StateMark)) {
        if (std::ranges::none_of(views, [&](const auto& x) { return x.name == v; })) { LOGOS_TRY_VOID(run_sql(ctx, std::format("drop view {}.{}", schema, in_quotes(v)))); }
    }
    for (const auto& v: views) {
        const std::string name = schema + "." + in_quotes(v.name);
        if (tried(ctx, std::format("create or replace view {} as {}", name, v.query))) continue;
        LOGOS_TRY_VOID(run_sql(ctx, std::format("drop view if exists {}", name)));      // other columns
        LOGOS_TRY_VOID(run_sql(ctx, std::format("create view {} as {}", name, v.query)));
    }
    return {};
}

Expected<void> drop_module(const std::string& name, bool cascade, Ctx& ctx)
{
    const auto& cat = ctx.st->catalog();
    const uint64_t oid = cat.schema_oid(name).value_or(0);
    std::vector<std::string> drops;
    const auto drop_view = [&](const std::string& v) { drops.push_back(std::format("drop view {}.{}{}", in_quotes(name), in_quotes(v), cascade ? " cascade" : "")); };
    for (const auto& v: views_there(cat, oid, StateMark)) drop_view(v);
    for (const auto& v: views_there(cat, oid, EventMark)) {
        drop_view(v);
        drops.push_back(std::format("drop function if exists {}.{}()", in_quotes(name), in_quotes(v + "_insert")));
    }
    for (const auto& f: cat.functions(oid, "")) {
        if (f->language != "reeve") continue;
        std::string types;
        for (const auto* a: f->inputs()) types += (types.empty() ? "" : ", ") + a->type_name;
        drops.push_back(std::format("drop {} {}.{}({}){}", f->kind == 'p' ? "procedure" : "function", in_quotes(name), in_quotes(f->name), types, cascade ? " cascade" : ""));
    }
    for (const auto& x: drops) { LOGOS_TRY_VOID(run_sql(ctx, x)); }
    // The schema goes with it, unless it has something else in it.
    if (auto r = tried(ctx, "drop schema " + in_quotes(name)); !r && sqlstate(r.error()) != "2BP01") return r;
    return {};
}

namespace {

Actors& actors_of(Ctx& ctx)
{
    auto& of = state_of(*ctx.session);
    if (!of.actors && !of.own_actors) of.own_actors = session_actors();
    return of.actors ? *of.actors : *of.own_actors;
}

}

Expected<std::string> examine_actor(const std::string& id, bool would, const std::string& facts, const std::function<Expected<void>(const std::string& module)>& may, Ctx& ctx)
{
    return actors_of(ctx).examine(ctx, id, would, facts, may);
}

Expected<SqlRows> state_rows(std::string_view state, const std::optional<std::string>& actor, Ctx& ctx)
{
    const size_t s = state.rfind('.'), a = s == std::string_view::npos ? s : state.rfind('.', s - 1);
    if (a == std::string_view::npos) return fail("22023", "reeve_state takes \"module.actor.state\"");
    // Its reader's rights are those on the view (Binder::need_state).
    const auto& cat = ctx.st->catalog();
    const auto schema = cat.schema_oid(state.substr(0, a));
    if (!schema || !cat.view(rel_key(*schema, std::format("{}_{}", state.substr(a + 1, s - a - 1), state.substr(s + 1))))) {
        return fail("42P01", std::format("there is no view of the state `{}`", state), "CREATE MODULE makes the views of a module's open states, `pub state`");
    }
    return actors_of(ctx).rows(ctx, state.substr(0, a), state.substr(a + 1, s - a - 1), state.substr(s + 1), actor);
}

// ---- Calls

namespace {

struct Called {
    std::shared_ptr<const Program> program;
    int code{-1};
    const Fn* fn{};
};
Expected<Called> called(const Function& f, Ctx& ctx)
{
    if (!ctx.session) return sql_error("0A000", std::format("function {} is called where no session runs it", f.name));
    const std::string module = ctx.st->catalog().schema_name(f.schema);
    Called c;
    LOGOS_TRY(c.program, module_named(ctx, module));
    const Module& m = *c.program->module;
    for (size_t i = 0; i < m.fns.size(); i++) {
        if (m.fns[i]->actor < 0 && m.fns[i]->name == f.body) {
            c.code = int(i);
            c.fn = m.fns[i].get();
        }
    }
    if (!c.fn || !c.fn->pub) return fail("42883", std::format("the module `{}` has no open function `{}`", module, f.body), "CREATE OR REPLACE MODULE makes the functions of a module anew");
    return c;
}

Expected<Val> result_of(const Function& f, std::span<const Value> args, Ctx& ctx, Run& run)
{
    LOGOS_TRY_VOID(settings_fit(f));
    const size_t dot = f.body.find('.');
    Called c;
    if (dot == std::string::npos) { LOGOS_TRY(c, called(f, ctx)); }
    const auto in = f.call_args();
    std::vector<Val> vs;
    vs.reserve(args.size());
    for (size_t i = 0; i < args.size(); i++) {
        LOGOS_TRY(auto v, from_sql(args[i], i < in.size() ? in[i]->type : SqlType{args[i].type}));
        vs.push_back(std::move(v));
    }
    if (dot != std::string::npos) {           // an actor's
        const std::string module = ctx.st->catalog().schema_name(f.schema), actor = f.body.substr(0, dot);
        LOGOS_TRY(const auto p, module_named(ctx, module));
        const auto& all = p->module->actors;
        const auto a = std::ranges::find(all, actor, &Actor::name);
        if (a == all.end()) return fail("42883", std::format("the module `{}` has no actor `{}`", module, actor), "CREATE OR REPLACE MODULE makes the functions of a module anew");
        return run.from_sql_to(*p, int(a - all.begin()), f.body.substr(dot + 1), std::move(vs));
    }
    LOGOS_TRY(auto v, run.call(c.program, c.code, std::move(vs)));
    if (v.is(VT::relation)) return run.rows(v);   // a client gets its rows
    return v;
}

Expected<Value> given(const Val& v, SqlType t, TextPool& pool)
{
    if (v.null()) return Value::null_of(t.id);
    if (t.id == TypeId::jsonb) return to_jsonb(v, pool);
    LOGOS_TRY(auto x, to_sql(v, pool));
    if (x.v.type != t.id || t.id == TypeId::array) { LOGOS_TRY(x.v, cast(x.v, t, pool, true)); }
    return own(x.v, pool);
}

}

Expected<Value> call_function(const Function& f, std::span<const Value> args, Ctx& ctx)
{
    if (f.name == "module" && f.args.empty()) return Value::of_text(TypeId::text, ctx.pool.keep(f.body));
    if (f.setof) {
        LOGOS_TRY(auto rows, call_function_rows(f, args, ctx));
        if (rows.empty()) return Value::null_of(f.ret.id);
        if (f.cols.empty()) return rows[0][0];
        return Value::of_text(TypeId::record, ctx.pool.keep(make_record(rows[0])));
    }
    Run run(ctx);
    LOGOS_TRY(auto v, result_of(f, args, ctx, run));
    if (f.kind == 'p' || f.ret_void) return Value::of_text(TypeId::text, "");
    return given(v, f.ret, ctx.pool);
}

Expected<std::vector<std::vector<Value>>> call_function_rows(const Function& f, std::span<const Value> args, Ctx& ctx)
{
    std::vector<std::vector<Value>> out;
    if (f.name == "test" && f.inputs().empty()) {
        LOGOS_TRY(auto p, module_named(ctx, ctx.st->catalog().schema_name(f.schema)));
        for (size_t i = 0; i < p->test_codes.size(); i++) {
            LOGOS_TRY(const uint64_t sub, ctx.session->sub_begin());
            Expected<Val> r = Val();
            // The values at an error's places are told.
            auto& state = state_of(*ctx.session);
            Trace own;
            struct Held {
                Trace*& at;
                Trace* const was;
                ~Held() { at = was; }
            } held{state.trace, state.trace};
            if (!state.trace) state.trace = &own;
            {
                const ActorsHere actors(*ctx.session, ctx);
                Run run(ctx);
                run.testing = true;
                r = run.call(p, p->test_codes[i], {});
            }
            LOGOS_TRY_VOID(ctx.session->sub_end(sub, true));
            Value why = Value::null_of(TypeId::jsonb);
            if (!r) {
                if (!has_sqlstate(r.error()) || sqlstate(r.error()) == "57014") return Unexpected(std::move(r.error()));
                LOGOS_TRY(auto e, error_value(r.error()));
                LOGOS_TRY(auto frames, from_json(error_frames(*state.trace)));
                state.trace->caught();
                auto& d = e.as<DocO>();
                auto shape = std::make_shared<Shape>(*d.shape);
                shape->names.emplace_back("frames");
                d.shape = std::move(shape);
                d.v.push_back(std::move(frames));
                LOGOS_TRY(why, to_jsonb(e, ctx.pool));
            }
            out.push_back({Value::of_text(TypeId::text, ctx.pool.keep(p->module->tests[i]->name)), Value::of_bool(bool(r)), why});
        }
        return out;
    }
    if (is_library(f)) {
        for (const auto& [name, text]: *texts_in(f)) out.push_back({Value::of_text(TypeId::text, ctx.pool.keep(name)), Value::of_text(TypeId::text, ctx.pool.keep(text))});
        return out;
    }
    if (!f.setof) {
        LOGOS_TRY(auto v, call_function(f, args, ctx));
        out.push_back({v});
        return out;
    }
    Run run(ctx);
    LOGOS_TRY(auto v, result_of(f, args, ctx, run));
    if (v.null()) return out;
    if (!v.is(VT::array)) return fail("42804", std::format("`{}` gives {}, rows expected", f.name, kind_of(v)));
    for (const auto& x: v.as<ArrayO>().v) {
        std::vector<Value> row;
        if (f.cols.empty()) {
            LOGOS_TRY(auto y, given(x, f.ret, ctx.pool));
            row.push_back(y);
        }
        else {
            const auto& d = x.as<DocO>();
            for (const auto& [n, t]: f.cols) {
                const int k = d.shape->find(n);
                LOGOS_TRY(auto y, given(k < 0 ? Val() : d.v[size_t(k)], t, ctx.pool));
                row.push_back(y);
            }
        }
        out.push_back(std::move(row));
    }
    return out;
}

}
