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

// The modules of a database as services: the session's part (docs/reeve-services-design.md, "SV5 in detail").

#include "internal.hpp"

#include "../reeve/reeve.hpp"
#include "../reeve/served.hpp"

#include <memoria/sql/module_service.hpp>

#include <memoria/core/tools/writ_documents.hpp>

#include <algorithm>
#include <format>

namespace memoria::sql {

using namespace session_impl;

namespace {

[[maybe_unused]] const bool Told = (reeve_may_write = &reeve::module_function_may_write, true);

using reeve::Served;
using reeve::ServedBy;
using reeve::ServedMethod;
using reeve::ServedP;

PermNeed need_of(const Function& f)
{
    PermNeed n;
    n.rid = f.oid;
    n.kind = 'f';
    n.what = f.kind == 'p' ? "procedure" : "function";
    n.name = f.name;
    n.privs = priv::execute;
    return n;
}

// The rights that a SELECT of the function, or a CALL, asks for.
Expected<void> may_call(Engine& e, const std::string& module, const Function& f)
{
    LOGOS_TRY_VOID(schema_usage(e, module));
    return check_perms(e, {need_of(f)});
}

reeve::SessionState& state_of(Engine& e)
{
    EngineSession session(e);
    return reeve::state_of(session);
}

// What there is by the catalog that the session has now, for its role.
reeve::ServedAll& served_of(Engine& e)
{
    auto& st = state_of(e);
    const uint64_t version = e.st->version(), who = e.st->catalog().has_roles() ? current_who(e).rid : 0;
    if (!st.served || st.served->version != version || st.served->who != who) {
        st.served = std::make_shared<reeve::ServedAll>();
        st.served->version = version;
        st.served->who = who;
    }
    return *st.served;
}
Expected<ServedP> served(Engine& e, std::string_view module)
{
    auto& all = served_of(e);
    if (const auto it = all.modules.find(module); it != all.modules.end()) return it->second;
    LOGOS_TRY(auto r, reeve::serve_module(e.st->catalog(), state_of(e), database_name(*e.st), module, [&](const Function& f) { return check_perms(e, {need_of(f)}).has_value(); }));
    all.modules.emplace(std::string(module), r);
    return r;
}

std::vector<std::string> modules_of(const SessionCatalog& cat)
{
    std::vector<std::string> r;
    for (const auto& f: cat.contents().functions) {
        if (f->language == "reeve" && f->name == "module" && f->args.empty()) r.push_back(cat.schema_name(f->schema));
    }
    std::ranges::sort(r);
    return r;
}

Unexpected no_interface(std::string_view interface)
{
    return sql_error_detail_hint("3F000", std::format("there is no interface `{}` here", interface), "", "an interface is called DATABASE.MODULE");
}
// The module that an interface is of.
Expected<std::string> module_of(Engine& e, std::string_view interface)
{
    const std::string prefix = reeve::interface_prefix(database_name(*e.st)) + ".";
    if (!interface.starts_with(prefix)) return no_interface(interface);
    const auto module = interface.substr(prefix.size());
    if (!reeve::is_module(e.st->catalog(), module)) return no_interface(interface);
    return std::string(module);
}

// Whose own command it is: actors are asked by their identifiers alone, and the command says which kind of actors has it.
Expected<ServedP> of_actors(Engine& e, uint64_t command)
{
    auto& all = served_of(e);
    if (!all.all_actors) {
        for (const auto& m: modules_of(e.st->catalog())) {
            const auto s = served(e, m);
            if (!s) continue;                 // it cannot be a service, and has none of its commands
            for (const auto& [code, x]: (*s)->methods) if (x.by == ServedBy::event || x.by == ServedBy::ask) all.actors.emplace(code, m);
        }
        all.all_actors = true;
    }
    const auto it = all.actors.find(command);
    if (it == all.actors.end()) return ServedP();
    return served(e, it->second);
}

uint64_t code_of(std::span<const uint8_t> command)
{
    std::vector<uint64_t> words((command.size() + 7) / 8);
    std::ranges::copy(command, reinterpret_cast<uint8_t*>(words.data()));
    const auto root = writ_image_root(words);
    if (!root) return 0;
    const auto m = logos::writ::as_tinymap_ref(*root, nullptr);
    return m.is_null() ? 0 : m.schema_type_code();
}

}

namespace session_impl {

Expected<FunctionP> EngineSession::open_function(std::string_view module, std::string_view name)
{
    const auto& cat = e_.st->catalog();
    auto& known = e_.opened;
    const auto who = cat.has_roles() ? current_user_of(e_) : std::string();
    if (known.version != cat.version || known.who != who) {
        known.version = cat.version;
        known.who = who;
        known.all.clear();
    }
    if (const auto it = known.all.find(std::pair(module, name)); it != known.all.end()) return it->second;
    LOGOS_TRY_VOID(schema_usage(e_, std::string(module)));
    FunctionP r;
    if (const auto oid = cat.schema_oid(module)) {         // none: a module that is only tried
        for (auto& f: cat.functions(*oid, name)) {
            if (f->language != "reeve") continue;
            LOGOS_TRY_VOID(check_perms(e_, {need_of(*f)}));
            r = std::move(f);
            break;
        }
    }
    known.all.emplace(std::pair(std::string(module), std::string(name)), r);
    return r;
}

Expected<void> EngineSession::with_settings(const Function& f, const std::function<Expected<void>()>& run)
{
    const NonAtomic na(e_, false);
    FnSettings fs(e_);
    LOGOS_TRY_VOID(fs.enter(f));
    return pl_call(e_, run);
}

Expected<std::string> module_interface(Engine& e, std::string_view module)
{
    if (!reeve::is_module(e.st->catalog(), module)) return sql_error_detail_hint("3F000", std::format("there is no module `{}`", module), "", "CREATE MODULE makes one");
    LOGOS_TRY_VOID(schema_usage(e, std::string(module)));
    // Not a kept one: the statement's transaction may have a catalog of its own.
    LOGOS_TRY(const auto s, reeve::serve_module(e.st->catalog(), state_of(e), database_name(*e.st), module, [&](const Function& f) { return check_perms(e, {need_of(f)}).has_value(); }));
    return reeve::description_json(module, *s->told);
}

service::DescriptionP module_description(Engine& e, std::string_view module)
{
    if (!reeve::is_module(e.st->catalog(), module)) return nullptr;
    const auto s = reeve::serve_module(e.st->catalog(), state_of(e), database_name(*e.st), module, [](const Function&) { return true; });
    return s ? (*s)->all->read : nullptr;
}

}

std::vector<std::string> module_interfaces(const Database& session, bool open)
{
    Engine& e = DatabaseAccess::engine(session);
    (void)e.st->refresh();                    // its error is the next statement's
    std::vector<std::string> r;
    const std::string prefix = reeve::interface_prefix(database_name(*e.st)) + ".";
    for (auto& m: modules_of(e.st->catalog())) if (!open || schema_usage(e, m)) r.push_back(prefix + m);
    return r;
}

std::optional<uint64_t> actor_mark(std::span<const uint8_t> ref)
{
    const auto a = reeve::actor_in(ref);
    return a ? std::optional(a->mark) : std::nullopt;
}

Expected<std::vector<uint8_t>> describe_module(Database& session, std::string_view interface)
{
    StackAnchor anchor;
    std::vector<uint8_t> r;
    Engine& e = DatabaseAccess::engine(session);
    LOGOS_TRY_VOID(run_inner(session, Engine::InnerAs::reads, std::format("description of {}", interface), [&](Ctx&, Storage&) -> Expected<void> {
        LOGOS_TRY(const auto module, module_of(e, interface));
        LOGOS_TRY_VOID(schema_usage(e, module));
        LOGOS_TRY(const auto s, served(e, module));
        r.assign(s->told->image.begin(), s->told->image.end());
        return {};
    }));
    return r;
}

Expected<std::optional<ModuleAnswer>> call_module(Database& session, const ModuleCall& call)
{
    StackAnchor anchor;
    Engine& e = DatabaseAccess::engine(session);
    if (e.st->in_transaction()) return sql_error("25001", "a call of a module is not made in a transaction");
    const uint64_t code = code_of(call.command);
    std::string self;
    if (!call.actor.empty()) {
        const auto ref = reeve::actor_in(call.actor);
        LOGOS_TRY_VOID(e.st->refresh());
        EngineSession of(e);
        LOGOS_TRY(const uint64_t mark, reeve::mark_here(of)());
        if (!ref || !mark || ref->mark != mark) return sql_error("02000", "there is no such actor");
        self = ref->id;
    }
    // How it is run is known before its statement begins, and that may find a later catalog: once more then.
    for (;;) {
        LOGOS_TRY_VOID(e.st->refresh());
        const uint64_t version = e.st->version();
        ServedP s;
        if (!self.empty()) { LOGOS_TRY(s, of_actors(e, code)); }
        else {
            LOGOS_TRY(const auto module, module_of(e, call.interface));
            LOGOS_TRY(s, served(e, module));
        }
        if (call.digest && (!s || s->told->digest != *call.digest)) return std::optional<ModuleAnswer>();
        const auto it = s ? s->methods.find(code) : std::unordered_map<uint64_t, ServedMethod>::const_iterator();
        if (!s || it == s->methods.end() || self.empty() == (it->second.by == ServedBy::event || it->second.by == ServedBy::ask)) {
            return sql_error("22023", std::format("{}: there is no such command", self.empty() ? std::string(call.interface) : "the actor"));
        }
        const ServedMethod& m = it->second;
        const std::string& module = s->program->module->name;
        const std::string name = std::format("{}.{}", self.empty() ? module : module + "." + s->program->module->actors[size_t(m.actor)].name, m.is->name);
        if (!m.is->outputs.empty() && !call.takes_rows) return sql_error("22023", std::format("{} sends rows, and its caller has opened no stream for them", name));
        if (call.begins) call.begins(name);
        using As = Engine::InnerAs;
        const bool waits = m.by == ServedBy::task || m.by == ServedBy::event || m.by == ServedBy::ask;
        const As as = waits ? As::task : m.by == ServedBy::sql || !function_may_write(*e.st, *m.sql) ? As::reads : As::writes;
        bool later = false;
        reeve::ActionRun done;
        reeve::ServedAnswer a;
        auto r = run_inner(session, as, "call of " + name, [&](Ctx& ctx, Storage& st) -> Expected<void> {
            if (st.version() != version) {
                later = true;
                return {};
            }
            LOGOS_TRY_VOID(may_call(e, module, *m.sql));
            const auto serve = [&]() -> Expected<void> {
                LOGOS_TRY(a, reeve::serve(*s, m, self, call.command, ctx, done));
                return {};
            };
            const bool own = m.by == ServedBy::function || m.by == ServedBy::task;      // the rest is said to an actor
            if (own && reeve::has_settings(*m.sql)) {
                LOGOS_TRY_VOID(reeve::settings_fit(*m.sql));
                return EngineSession(e).with_settings(*m.sql, serve);
            }
            const NonAtomic na(e, waits);
            return serve();
        });
        if (later && r) continue;
        ModuleAnswer to;
        if (r) {
            to.reply = std::move(a.reply);
            to.rows = std::move(a.rows);
        }
        else {
            LOGOS_TRY(to.reply, reeve::serve_failure(*s, m, r.error(), done));
            to.cancelled = sqlstate(r.error()) == "57014";
            to.partly = !done.nothing_done();
        }
        to.streams = !m.is->outputs.empty();
        return std::optional(std::move(to));
    }
}

}
