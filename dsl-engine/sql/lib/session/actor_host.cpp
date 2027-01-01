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

// What the actors of a database need of its sessions (docs/reeve-actors-design.md, 8).

#include "internal.hpp"

#include "../reeve/actor_server.hpp"
#include "../reeve/vm.hpp"

#include <memoria/circuit/packed.hpp>

namespace memoria::sql {

using namespace session_impl;

namespace session_impl {

Expected<void> run_inner(Database& session, Engine::InnerAs as, std::string_view title, const std::function<Expected<void>(Ctx&, Storage&)>& body)
{
    constexpr std::string_view Text = "do '' language reeve";
    Engine& e = DatabaseAccess::engine(session);
    LOGOS_TRY(const auto parsed, e.plans->parse(Text));
    LOGOS_TRY(auto run, session.prepare(parsed.at(0), {}, title.empty() ? Text : title));
    e.inner = &body;
    e.inner_as = as;
    auto r = run.step();
    e.inner = nullptr;
    e.inner_as = {};
    if (!r) return Unexpected(std::move(r.error()));
    return {};
}

}

namespace {

constexpr auto AsTask = Engine::InnerAs::task;


// What a module is among the database's objects: its owner is the module's, whoever has the schema.
FunctionP module_function(const SessionCatalog& cat, const std::string& module)
{
    const auto schema = cat.schema_oid(module);
    if (!schema) return nullptr;
    for (const auto& f: cat.functions(*schema, "module")) if (f->language == "reeve" && f->args.empty()) return f;
    return nullptr;
}

Expected<void> run_action(Database& session, const std::string& module, const std::function<Expected<void>(Ctx&)>& fn)
{
    Engine& e = DatabaseAccess::engine(session);
    return run_inner(session, AsTask, {}, [&](Ctx& ctx, Storage& st) -> Expected<void> {
        const auto& cat = st.catalog();
        const FunctionP of = module_function(cat, module);
        if (!of) return sql_error("3F000", std::format("there is no module `{}` any more", module));
        if (cat.has_roles()) {
            // As if the owner had logged in: RESET and SET SESSION AUTHORIZATION lead to nobody else.
            const std::string owner = role_name_of(e, cat.owner_of(of->oid));
            session_of(e).reset_values["session_authorization"] = owner;
            e.settings["session_authorization"] = owner;
            e.settings.erase("role");
            e.identity_stale = true;
            st.user_changed();
        }
        const NonAtomic na(e, true);
        return fn(ctx);
    });
}

// ---- The outbox (docs/reeve-actors-design.md, 8)

using reeve::ActorServer;
using circuit::PackReader;
using circuit::PackWriter;

// The rows that shards of this mark may not have. Others are of a database that this one was copied from.
Expected<void> resume_outbox(Database& session, ActorServer& host)
{
    uint64_t last = 0;
    LOGOS_TRY_VOID(run_inner(session, AsTask, {}, [&](Ctx&, Storage& st) {
        return st.outbox([&](uint64_t number, std::span<const uint8_t> value) -> Expected<void> {
            PackReader from(value);
            if (from.fixed() != host.mark()) return {};
            ActorServer::Given m;
            m.actor = from.number();
            m.type = from.text();
            if (!from.ok) return sql_error("XX001", std::format("the message {} of the outbox cannot be read", number));
            const auto bytes = value.last(from.left());
            m.message.assign(bytes.begin(), bytes.end());
            host.expect(number, {std::move(m)});
            last = number;
            return {};
        });
    }));
    if (last) host.carry(last);
    return {};
}

// Versions of modules that were committed and of which the shards were not told.
Expected<void> resume_types(Database& session, ActorServer& host)
{
    ActorServer::Types types;
    LOGOS_TRY_VOID(run_inner(session, AsTask, {}, [&](Ctx& ctx, Storage& st) -> Expected<void> {
        LOGOS_TRY(types, reeve::new_types(host, st.catalog(), reeve::state_of(*ctx.session), {}));
        return {};
    }));
    if (!types.empty()) host.tell(host.next_types(), types);
    return {};
}
Expected<void> resume_all(Database& session, ActorServer& host)
{
    LOGOS_TRY_VOID(resume_types(session, host));
    return resume_outbox(session, host);
}

ActorServer& server_of(const std::shared_ptr<ActorHost>& h) { return static_cast<ActorServer&>(*h); }

}

Expected<std::shared_ptr<ActorHost>> ActorHost::open(const std::string& directory, const Settings& settings)
{
    return reeve::open_server(directory, settings, {[] { return make_bench(""); }, run_action, [](Database& session) { return session.interrupt(); }, resume_all});
}

namespace session_impl {

Expected<std::shared_ptr<ActorHost>> EngineSession::actor_host(bool make)
{
    if (!e_.domains || !e_.domains->actors) {
        return sql_error_detail_hint("0A000", "this database has no actors: they run in msqld, on the main branch of a database in a file", "",
                                     "in a module's tests they run anywhere: `test \"..\" { .. }`, `select * from module.test()`");
    }
    StackSuspend suspend;         // the server may open them on another thread
    return e_.domains->actors(make);
}

Expected<void> EngineSession::at_commit(Ctx& ctx, std::shared_ptr<ActorHost> to, ToActor message)
{
    LOGOS_TRY(const auto how, show_setting(e_, "actor_send"));
    if (how != "async") {
        // What is wrong with the message is an error of the statement.
        e_.at_commit_surely = true;
        constexpr uint64_t Made = std::numeric_limits<uint64_t>::max();
        const auto it = e_.actor_sent.find(message.actor);
        const uint64_t mine = !message.type.empty() ? Made : it == e_.actor_sent.end() ? 0 : it->second;
        if (mine != Made) {
            LOGOS_TRY(const bool takes, server_of(to).takes(ctx, message.actor, mine));
            if (!takes) return sql_error_detail_hint("53400", "too many messages wait for this actor", "", "it takes them one after another: send again later");
        }
        e_.actor_sent[message.actor] = mine == Made ? Made : mine + 1;
    }
    e_.at_commit_to = std::move(to);
    e_.at_commit.push_back(std::move(message));
    e_.at_commits++;
    return {};
}

Expected<bool> actors_before_commit(Engine& e)
{
    if (!e.modules_changed.empty()) {
        EngineSession session(e);
        LOGOS_TRY(const auto host, reeve::host_if_any(session));
        if (host) {
            LOGOS_TRY(e.actor_types, reeve::new_types(*host, e.st->catalog(), reeve::state_of(session), e.modules_changed));
            e.actor_types_number = host->next_types();
            e.actor_types_to = host;
        }
    }
    if (e.at_commit.empty() || !e.at_commit_surely) return false;
    auto& host = server_of(e.at_commit_to);
    auto& st = *e.st;
    std::vector<ActorServer::Given> all;
    for (auto& m: std::exchange(e.at_commit, {})) all.push_back({m.actor, std::move(m.message), std::move(m.type)});
    if (!st.has_writer()) {
        LOGOS_TRY_VOID(host.give(std::move(all)));
        return false;
    }
    LOGOS_TRY(const uint64_t last, st.outbox_last());
    LOGOS_TRY_VOID(st.forget_outbox(std::min(last, host.delivered())));
    const uint64_t first = std::max(last, host.carried()) + 1;
    uint64_t n = first;
    for (const auto& m: all) {
        PackWriter to;
        to.fixed(host.mark());
        to.number(m.actor);
        to.text(m.type);
        to.out.insert(to.out.end(), m.message.begin(), m.message.end());
        LOGOS_TRY_VOID(st.put_outbox(n++, to.out));
    }
    host.expect(first, std::move(all));
    e.outbox_to = n - 1;
    return true;
}

void actors_at_end(Engine& e, bool committed)
{
    const auto all = std::exchange(e.at_commit, {});
    const auto to = std::exchange(e.at_commit_to, nullptr);
    const uint64_t outbox = std::exchange(e.outbox_to, 0);
    const auto types = std::exchange(e.actor_types, {});
    const auto types_to = std::exchange(e.actor_types_to, nullptr);
    e.modules_changed.clear();
    e.at_commit_surely = false;
    e.actor_sent.clear();
    if (committed && !types.empty()) server_of(types_to).tell(e.actor_types_number, types);      // before any message of its
    if (!committed || !to) return;
    if (outbox) server_of(to).carry(outbox);
    for (const auto& m: all) server_of(to).send({m.actor, m.message, m.type});
}

// The answer shows all that the actor has, which `pub` does not give to others: it is for whoever may define the module.
Expected<std::string> examine_actor(const Engine& e, std::string_view id, bool would, std::string_view facts, Ctx& ctx)
{
    const auto may = [&](const std::string& module) -> Expected<void> {
        const auto& cat = e.st->catalog();
        const Who me = current_who(e);
        if (!cat.has_roles()) return {};
        const FunctionP of = module_function(cat, module);
        if (of && has_privs_of(*e.st, me, cat.owner_of(of->oid))) return {};
        return sql_error_detail_hint("42501", std::format("must be owner of module {}", module), "", "the answer shows all of an actor's state; `pub state` and `pub fn` are for others");
    };
    return reeve::examine_actor(std::string(id), would, std::string(facts), may, ctx);
}

// Those of modules that the user owns, all of them for a superuser.
std::vector<std::vector<SessionCell>> refused_rows(const Engine& e)
{
    std::vector<std::vector<SessionCell>> rows;
    if (!e.domains || !e.domains->actors) return rows;
    const StackSuspend suspend;
    const auto host = e.domains->actors(false);
    if (!host || !*host) return rows;
    auto all = (*host)->refused();
    if (!all) return rows;
    const auto& cat = e.st->catalog();
    const Who me = current_who(e);
    const auto text = [](std::string s) { return s.empty() ? SessionCell() : SessionCell(std::move(s)); };
    for (auto& r: *all) {
        if (cat.has_roles() && !me.super) {
            const FunctionP of = module_function(cat, r.module);
            if (!of || !has_privs_of(*e.st, me, cat.owner_of(of->oid))) continue;
        }
        rows.push_back({r.time * 1000 + UNIX_EPOCH_DAYS * USECS_PER_DAY, text(std::move(r.module)), std::move(r.actor), std::move(r.event), std::move(r.arguments), std::move(r.why)});
    }
    return rows;
}

}

}
