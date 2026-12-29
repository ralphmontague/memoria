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

#include "served.hpp"

#include "actor_server.hpp"
#include "reeve.hpp"

#include <memoria/sql/errors.hpp>

#include <algorithm>
#include <format>

namespace memoria::sql::reeve {

namespace {

using WireType = service::Type;
using service::Presence;

constexpr size_t MostFields = 52;             // of a tiny map
constexpr size_t MostRows = 1 << 30;          // bytes, as an `In<T>` has
constexpr std::string_view AnyActor = "reeve.Actor";

WireType simple(WireType::Kind k, uint8_t bits = 0, bool sign = false)
{
    WireType t;
    t.kind = k;
    t.bits = bits;
    t.sign = sign;
    return t;
}
WireType with(WireType::Kind k, std::vector<WireType> args)
{
    WireType t;
    t.kind = k;
    t.args = std::move(args);
    return t;
}
WireType reference(std::string to)
{
    WireType t;
    t.kind = WireType::ref;
    t.name = std::move(to);
    return t;
}
service::Field field_of(std::string name, size_t key, WireType t)
{
    service::Field f;
    f.name = std::move(name);
    f.key = uint8_t(key);
    f.presence = t.kind == WireType::option ? Presence::optional : t.kind == WireType::any ? Presence::dynamic : Presence::required;
    f.type = std::move(t);
    return f;
}

// One open thing of a module, as the catalog has it.
struct Open {
    FunctionP sql;
    Pos pos{};
    ServedMethod m;
    std::string name;                         // the method's
};

const std::vector<Param> NoParams;

std::vector<Open> open_of(const SessionCatalog& cat, const Program& p)
{
    std::vector<Open> r;
    const Module& m = *p.module;
    const auto schema = cat.schema_oid(m.name);
    if (!schema) return r;
    for (const auto& f: cat.functions(*schema, "")) {
        if (f->language != "reeve" || (f->args.empty() && (f->name == "module" || f->name == "test"))) continue;
        Open o;
        o.sql = o.m.sql = f;
        o.name = f->name;
        const size_t dot = f->body.find('.');
        if (dot == std::string::npos) {
            const auto it = std::ranges::find_if(m.fns, [&](const auto& x) { return x->actor < 0 && x->pub && x->name == f->body; });
            if (it == m.fns.end()) continue;
            o.pos = (*it)->pos;
            o.m.by = (*it)->kind == FnKind::task ? ServedBy::task : ServedBy::function;
            o.m.code = int(it - m.fns.begin());
            o.m.params = &(*it)->params;
            o.m.ret = &(*it)->ret;
        }
        else {
            const auto a = std::ranges::find(m.actors, std::string_view(f->body).substr(0, dot), &Actor::name);
            if (a == m.actors.end()) continue;
            o.m.by = ServedBy::sql;
            o.m.actor = int(a - m.actors.begin());
            o.m.what = f->body.substr(dot + 1);
            if (o.m.what == "new") {
                const auto h = std::ranges::find_if(a->handlers, [](const auto& x) { return x->event == "new"; });
                o.pos = a->pos;
                o.m.params = h == a->handlers.end() ? &NoParams : &(*h)->params;
            }
            else if (const auto e = std::ranges::find_if(a->rels, [&](const Rel& x) { return x.is_event(o.m.what); }); e != a->rels.end()) {
                o.pos = e->pos;
                o.m.params = &e->cols;
            }
            else {
                const auto fn = std::ranges::find_if(a->fns, [&](int i) { return m.fns[size_t(i)]->name == o.m.what; });
                if (fn == a->fns.end()) continue;
                o.pos = m.fns[size_t(*fn)]->pos;
                o.m.params = &m.fns[size_t(*fn)]->params;
                o.m.ret = &m.fns[size_t(*fn)]->ret;
            }
        }
        const bool of_actor = o.m.by == ServedBy::sql && o.m.what != "new";
        if (o.m.params->size() + of_actor > MostFields || f->inputs().size() != o.m.params->size() + of_actor) continue;
        r.push_back(std::move(o));
    }
    std::ranges::sort(r, {}, [](const Open& o) { return std::pair(o.pos, o.name); });
    return r;
}

class Describer {
public:
    Describer(const SessionCatalog& cat, SessionState& st, const Program& p): cat_(cat), st_(st), p_(p)
    {
        service::Schema e;
        e.name = ErrorSchema;
        e.code = service::schema_code("reeve::Error");
        const auto text = simple(WireType::text), maybe = with(WireType::option, {text});
        const std::pair<const char*, WireType> fields[] = {{"kind", text}, {"message", text}, {"sqlstate", text}, {"detail", maybe}, {"hint", maybe},
                                                           {"data", simple(WireType::any)}, {"partly", simple(WireType::boolean)}};
        for (const auto& [n, t]: fields) e.fields.push_back(field_of(n, e.fields.size(), t));
        d.schemas.push_back(std::move(e));
    }

    service::Description d;

    WireType type(const Program& p, const Type& t)
    {
        auto r = bare(p, t);
        return t.opt && r.kind != WireType::any ? with(WireType::option, {std::move(r)}) : r;
    }

    // The method in its interface; `package`, `trait`: of the code of its command.
    void method(service::Interface& to, const Open& o, std::string_view path)
    {
        service::Method m;
        m.name = o.m.by == ServedBy::event || o.m.by == ServedBy::ask ? o.m.what : o.name;
        m.command.name = to.name + "__" + m.name;
        m.command.code = service::command_code(std::format("{}::{}", path, m.name));
        const auto put = [&](const std::string& name, WireType t) { m.command.fields.push_back(field_of(name, m.command.fields.size(), std::move(t))); };
        const auto& ps = *o.m.params;
        const auto has = [&](std::string_view n) { return std::ranges::any_of(ps, [&](const Param& x) { return x.name == n; }); };
        if (o.m.by == ServedBy::sql && o.m.what != "new") put(has("actor") ? "actor_id" : "actor", reference(p_.module->name + "." + p_.module->actors[size_t(o.m.actor)].name));
        for (const auto& x: ps) put(x.name, type(p_, x.type));
        WireType gives = simple(WireType::unit);
        if (o.m.by == ServedBy::event) gives = simple(WireType::any);      // its `reply`, if there is one
        else if (o.m.by == ServedBy::sql && o.m.what == "new") gives = reference(p_.module->name + "." + p_.module->actors[size_t(o.m.actor)].name);
        else if (o.m.ret) {
            gives = type(p_, *o.m.ret);
            const Schema* s = o.m.ret->elem ? own_schema(o.m.ret->elem->name) : nullptr;
            if (s && !o.m.ret->elem->opt && sent_as_schema(p_.module->name, *s)) {
                m.outputs.push_back({has("rows") ? "out" : "rows", type(p_, *o.m.ret->elem)});
                gives = simple(WireType::unit);
            }
        }
        WireType error = simple(WireType::schema);
        error.of = 0;
        m.result = with(WireType::result, {std::move(gives), std::move(error)});
        to.methods.push_back(std::move(m));
    }

private:
    const SessionCatalog& cat_;
    SessionState& st_;
    const Program& p_;
    std::vector<std::shared_ptr<const Program>> held_;
    std::map<std::string, int> numbers_;

    const Schema* own_schema(const std::string& name) const
    {
        const int k = p_.schema(name);
        return k >= 0 ? &p_.module->schemas[size_t(k)] : nullptr;
    }
    // Whose module's a name is; null: nobody knows.
    std::pair<const Program*, const Schema*> find(const Program& p, const std::string& name)
    {
        if (const int k = p.schema(name); k >= 0) return {&p, &p.module->schemas[size_t(k)]};
        const size_t dot = name.find('.');
        if (dot == std::string::npos) return {};
        for (const auto& u: p.module->uses) {
            if (u.service || u.as != std::string_view(name).substr(0, dot)) continue;
            auto q = module_in(cat_, st_, u.name);
            if (!q) return {};
            const Program& o = **q;
            held_.push_back(std::move(*q));
            const int k = o.schema(std::string_view(name).substr(dot + 1));
            if (k < 0) return {};
            return {&o, &o.module->schemas[size_t(k)]};
        }
        return {};
    }
    WireType bare(const Program& p, const Type& t)
    {
        if (t.elem) return with(WireType::seq, {type(p, *t.elem)});
        if (const auto s = scalar_type(t.name)) {
            switch (s->id) {
                case TypeId::boolean: return simple(WireType::boolean);
                case TypeId::int4: return simple(WireType::integer, 32, true);
                case TypeId::int8: return simple(WireType::integer, 64, true);
                case TypeId::float8: return simple(WireType::real, 64);
                case TypeId::bytea: return simple(WireType::bytes);
                default: return simple(WireType::text);
            }
        }
        if (t.name == "actor") return reference(std::string(AnyActor));
        if (!t.given() || t.name == "any" || t.name == "relation" || t.name == "fn") return simple(WireType::any);
        const auto [q, s] = find(p, t.name);
        if (!s || !sent_as_schema(q->module->name, *s)) return simple(WireType::any);
        const std::string name = q->module->name + "." + s->name;
        auto r = simple(WireType::schema);
        const auto [it, fresh] = numbers_.try_emplace(name, int(d.schemas.size()));
        r.of = it->second;
        if (!fresh) return r;
        auto& to = d.schemas.emplace_back();
        to.name = name;
        to.code = service::schema_code(q->module->name + "::" + s->name);
        std::vector<service::Field> fields;                    // `d.schemas` grows meanwhile
        for (const auto& f: s->fields) fields.push_back(field_of(f.name, fields.size(), type(*q, f.type)));
        d.schemas[size_t(r.of)].fields = std::move(fields);
        return r;
    }
};

// What an actor is asked itself, beside what SQL has for it; none where a database is named so that both interfaces would be called the same.
std::optional<Open> own_of(const Program& p, const Open& o, const std::string& interface)
{
    if (o.m.by != ServedBy::sql || o.m.what == "new" || p.module->name + "." + p.module->actors[size_t(o.m.actor)].name == interface) return std::nullopt;
    Open r = o;
    const auto& rels = p.module->actors[size_t(o.m.actor)].rels;
    r.m.by = std::ranges::any_of(rels, [&](const Rel& x) { return x.is_event(o.m.what); }) ? ServedBy::event : ServedBy::ask;
    return r;
}

Expected<ServiceDescriptionP> described(const SessionCatalog& cat, SessionState& st, const Program& p, const std::string& interface, const std::vector<const Open*>& all)
{
    const std::string& module = p.module->name;
    Describer to(cat, st, p);
    service::Interface functions;
    functions.name = interface;
    std::map<int, service::Interface> actors;
    for (const auto* o: all) {
        to.method(functions, *o, module);
        const auto own = own_of(p, *o, interface);
        if (!own) continue;
        const std::string& actor = p.module->actors[size_t(o->m.actor)].name;
        auto& i = actors[o->m.actor];
        i.name = module + "." + actor;
        to.method(i, *own, module + "::" + actor);
    }
    to.d.interfaces.push_back(std::move(functions));
    for (auto& [n, i]: actors) to.d.interfaces.push_back(std::move(i));
    LOGOS_TRY(const auto image, service::write_description(to.d));
    auto r = service_description(std::string(image.begin(), image.end()), interface);
    if (!r) return fail("0A000", std::format("the module `{}` cannot be a service: {}", module, sql_message(r.error())));
    return r;
}

// Whether a part of a type comes as a text and is none (Run::of_text).
bool comes_as_text(const Type& t)
{
    if (t.elem) return comes_as_text(*t.elem);
    if (const auto s = scalar_type(t.name)) return sent_as_text(s->id);
    return t.given() && t.name != "any" && t.name != "actor" && t.name != "relation" && t.name != "fn";      // a schema's fields are looked at
}

}

std::string interface_prefix(std::string_view database)
{
    std::string r;
    for (const char c: database) {
        const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        r += plain ? std::string(1, c) : std::format("%{:02X}", uint8_t(c));
    }
    return r;
}

Expected<ServedP> serve_module(const SessionCatalog& cat, SessionState& st, std::string_view database, std::string_view module, const std::function<bool(const Function&)>& may)
{
    auto r = std::make_shared<Served>();
    LOGOS_TRY(r->program, module_in(cat, st, module));
    const Program& p = *r->program;
    r->interface = interface_prefix(database) + "." + p.module->name;
    const auto open = open_of(cat, p);
    std::vector<const Open*> all, his;
    for (const auto& o: open) {
        all.push_back(&o);
        if (may(*o.sql)) his.push_back(&o);
    }
    LOGOS_TRY(r->all, described(cat, st, p, r->interface, all));
    if (his.size() == all.size()) r->told = r->all;
    else { LOGOS_TRY(r->told, described(cat, st, p, r->interface, his)); }
    const auto put = [&](const Open& o, const std::string& interface, const std::string& name) {
        ServedMethod m = o.m;
        m.is = r->all->read->interface(interface)->method(name);
        m.texts = std::ranges::any_of(*m.params, [](const Param& x) { return comes_as_text(x.type); });
        r->methods.emplace(m.is->command.code, std::move(m));
    };
    for (const auto& o: open) {
        put(o, r->interface, o.name);
        if (const auto own = own_of(p, o, r->interface)) put(*own, p.module->name + "." + p.module->actors[size_t(o.m.actor)].name, o.m.what);
    }
    return ServedP(std::move(r));
}

std::vector<std::string> misread(const service::Description& was, const service::Description& is)
{
    std::vector<std::string> r;
    const auto look = [&](std::string_view what, const std::string& name, const service::Schema& a, const service::Schema& b) {
        for (const auto& f: a.fields) {
            const auto g = std::ranges::find(b.fields, f.key, &service::Field::key);
            const std::string type = was.shown(f.type);
            if (g != b.fields.end() && g->name == f.name && is.shown(g->type) == type) continue;
            // One that is gone from the end is not there any more: that is no other thing in its place.
            if (g == b.fields.end() && std::ranges::none_of(b.fields, [&](const auto& x) { return x.name == f.name; })) continue;
            r.push_back(std::format("{} {}: at place {} was {}: {}, and now there is {}", what, name, f.key + 1, f.name, type, g == b.fields.end() ? "nothing" : g->name + ": " + is.shown(g->type)));
            return;
        }
    };
    for (const auto& s: was.schemas) {
        const auto t = std::ranges::find(is.schemas, s.name, &service::Schema::name);
        if (t != is.schemas.end()) look("the schema", s.name, s, *t);
    }
    for (const auto& i: was.interfaces) {
        const auto* j = is.interface(i.name);
        if (!j) continue;
        for (const auto& m: i.methods) if (const auto* n = j->method(m.name)) look("the function", m.name, m.command, n->command);
    }
    return r;
}

MarkHere mark_here(Session& session, bool testing)
{
    return [&session, testing]() -> Expected<uint64_t> {
        if (testing) return 0;
        LOGOS_TRY(const auto host, host_if_any(session));
        return host ? host->mark() : 0;
    };
}

Expected<ServedAnswer> serve(const Served& s, const ServedMethod& m, const std::string& self, std::span<const uint8_t> command, Ctx& ctx, ActionRun& done)
{
    const std::string& module = s.program->module->name;
    const Wire wire(*s.all->read, m.by == ServedBy::event || m.by == ServedBy::ask ? module + "." + s.program->module->actors[size_t(m.actor)].name : module, *m.is, mark_here(*ctx.session));
    LOGOS_TRY(auto argument, wire.argument(command));
    std::vector<Val> args = std::move(argument.as<DocO>().v);         // in the order of the command's fields
    Run run(ctx);
    run.action = &done;
    const size_t before = m.by == ServedBy::sql && m.what != "new";
    if (m.texts) {
        for (size_t i = 0; i < m.params->size(); i++) {
            const auto& p = (*m.params)[i];
            LOGOS_TRY(args[before + i], run.of_text(*s.program, std::move(args[before + i]), p.type, p.name));
        }
    }
    LOGOS_TRY(auto v, [&]() -> Expected<Val> {
        switch (m.by) {
            case ServedBy::function: case ServedBy::task: return run.call(s.program, m.code, std::move(args));
            case ServedBy::sql: return run.from_sql_to(*s.program, m.actor, m.what, std::move(args));
            case ServedBy::event: case ServedBy::ask: return run.ask_actor(*s.program, m.actor, m.what, self, std::move(args), m.by == ServedBy::event);
        }
        return Val();
    }());
    if (v.is(VT::relation)) { LOGOS_TRY(v, run.rows(v)); }
    ServedAnswer r;
    if (m.is->outputs.empty()) {
        if (m.is->result.args[0].kind == WireType::unit) v = Val();
        LOGOS_TRY(r.reply, wire.reply(v));
        return r;
    }
    r.streams = true;
    if (!v.null()) {
        if (!v.is(VT::array)) return fail("42804", std::format("`{}` gives {}, rows expected", m.what.empty() ? m.is->name : m.what, kind_of(v)));
        const auto& rows = v.as<ArrayO>().v;
        for (size_t i = 0; i < rows.size(); i++) {
            if ((i & 255) == 255) { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            LOGOS_TRY(const auto image, wire.message(rows[i], i));
            if (r.rows.bytes() + image.size() > MostRows) return fail("54000", std::format("{}.{}: more than {} MiB of rows", module, m.is->name, MostRows >> 20), "ask for a part of them at a time");
            r.rows.add(image);
        }
    }
    LOGOS_TRY(r.reply, wire.reply(Val()));
    return r;
}

Expected<Image> serve_failure(const Served& s, const ServedMethod& m, const Error& e, const ActionRun& run)
{
    const Wire wire(*s.all->read, s.program->module->name, *m.is);
    return wire.failure(e, !run.nothing_done());
}

}
