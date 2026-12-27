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
    if (t.name == "relation" || t.name == "fn" || t.name == "actor") return std::nullopt;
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

bool is_module(const SessionCatalog& c, std::string_view name) { return source_of(c, name) != nullptr; }

Expected<std::shared_ptr<const Program>> module_named(Ctx& ctx, std::string_view name)
{
    return module_in(ctx.st->catalog(), state_of(*ctx.session), name);
}
Expected<std::shared_ptr<const Program>> module_in(const SessionCatalog& cat, SessionState& st, std::string_view name)
{
    const auto f = source_of(cat, name);
    if (!f) return fail("3F000", std::format("there is no module `{}`", name), "CREATE MODULE makes one");
    auto it = st.modules.find(name);
    if (it != st.modules.end()) {
        if (it->second.source.lock() == f) return it->second.program;
        if (it->second.program->text == f->body) {
            it->second.source = f;
            return it->second.program;
        }
    }
    auto parsed = parse_module(f->body);
    if (!parsed.module) {
        const auto e = told(f->body, parsed.errors);
        return sql_error_detail_hint("42601", std::format("module {}: {}", name, sql_message(e.error())), sql_detail(e.error()), sql_hint(e.error()));
    }
    auto p = compile(parsed.module, f->body);
    st.modules[std::string(name)] = {f, p};
    return p;
}

Expected<Definition> define(std::string_view text)
{
    auto parsed = parse_module(text);
    if (!parsed.module) return told(text, parsed.errors);
    const Module& m = *parsed.module;
    Definition d;
    d.name = m.name;
    d.fns.push_back({"module", 'f', "", "text", ""});
    d.fns.push_back({"test", 'f', "", "table(test text, ok boolean, error jsonb)", ""});
    for (const auto& f: m.fns) {
        if (!f->pub || f->actor >= 0 || (f->kind != FnKind::fn && f->kind != FnKind::task)) continue;
        Definition::Fn x{f->name, f->kind == FnKind::task ? 'p' : 'f', {}, "jsonb", {}};
        bool can = true;
        for (const auto& p: f->params) {
            const auto t = sql_type(p.type);
            if (!t) {   // a relation: other modules call it
                can = false;
                break;
            }
            x.args += (x.args.empty() ? "" : ", ") + in_quotes(p.name) + " " + *t;
            x.types += (x.types.empty() ? "" : ", ") + *t;
        }
        if (!can) continue;
        if (f->ret.given()) {
            const Schema* s = nullptr;
            const Type& t = f->ret.elem ? *f->ret.elem : f->ret;
            for (const auto& q: m.schemas) if (q.name == t.name) s = &q;
            if (f->ret.elem && s && !s->open) {   // -> [Item]: rows
                x.returns = "table(";
                for (size_t i = 0; i < s->fields.size(); i++) x.returns += (i ? ", " : "") + in_quotes(s->fields[i].name) + " " + sql_type(s->fields[i].type).value_or("jsonb");
                x.returns += ")";
            }
            else x.returns = sql_type(f->ret).value_or("jsonb");
        }
        d.fns.push_back(std::move(x));
    }
    for (const auto& u: m.uses) if (!u.service) d.uses.emplace_back(u.name, u.pos);
    for (const auto& [n, at]: m.sql_functions) d.sql_functions.emplace_back(n, at);
    return d;
}

Expected<void> define_module(const Definition& d, std::string_view text, bool or_replace, Ctx& ctx)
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
                                             x.kind == 'p' ? std::string() : " returns " + x.returns, dollars(x.name == "module" ? text : std::string_view(x.name)));
        auto r = tried(ctx, make);
        if (!r && sqlstate(r.error()) == "42P13") {   // another result, other names: made anew
            LOGOS_TRY_VOID(run_sql(ctx, std::format("drop {} {}.{}({})", kind, schema, in_quotes(x.name), x.types)));
            r = run_sql(ctx, make);
        }
        if (!r) return r;
    }
    return {};
}

Expected<void> drop_module(const std::string& name, bool cascade, Ctx& ctx)
{
    const auto& cat = ctx.st->catalog();
    const uint64_t oid = cat.schema_oid(name).value_or(0);
    std::vector<std::string> drops;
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
    LOGOS_TRY(auto c, called(f, ctx));
    const auto in = f.call_args();
    std::vector<Val> vs;
    vs.reserve(args.size());
    for (size_t i = 0; i < args.size(); i++) {
        LOGOS_TRY(auto v, from_sql(args[i], i < in.size() ? in[i]->type : SqlType{args[i].type}));
        vs.push_back(std::move(v));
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
