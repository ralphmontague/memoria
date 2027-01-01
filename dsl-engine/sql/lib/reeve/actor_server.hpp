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

#pragma once

// What the sessions of a database ask of its actors' host (docs/reeve-actors-design.md, 8).

#include "actor_host.hpp"

#include <memoria/sql/actors.hpp>

#include <memoria/actors/shards.hpp>

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql::reeve {

struct SessionState;
struct ActorKind;
class Run;

// A module's text and those of the modules it uses, by their names; its version is their hash.
struct Texts {
    std::vector<std::pair<std::string, std::string>> all;
    std::string version;
};
using ModuleNamed = std::function<Expected<std::shared_ptr<const Program>>(std::string_view name)>;
Expected<Texts> texts_of(const Program& p, const ModuleNamed& module);

// A state's column as the asker's version of the module has it.
struct WantedColumn {
    std::string name;
    SqlType type;
    bool null{};
};

class ActorServer: public ActorHost {
public:
    // Of an identifier that this host gave; none: it is another.
    virtual std::optional<uint64_t> number_of(std::string_view id) const = 0;

    // A new identifier. The actor is made later, or never.
    virtual Expected<std::string> name(Ctx& ctx) = 0;
    // The version's texts are on the disk when it returns.
    virtual Expected<std::string> type(const Texts& texts, std::string_view module, std::string_view actor) = 0;
    // It waits for nothing. What comes to nothing is among the refused ones, or the answer to `call`. With a type the actor is made first.
    using Given = actors::Shards::Given;
    virtual void send(Given m, uint64_t call = 0) = 0;
    // Whether the actor takes one more message, when the transaction has `mine` for it already; an error if there is no such actor. The shard is
    // asked now and then: the caller may have the database's writer, and the shard's thread be in a flush.
    virtual Expected<bool> takes(Ctx& ctx, uint64_t actor, uint64_t mine) = 0;
    // All of them or none; durable when it returns. It waits whatever happens to the statement.
    virtual Expected<void> give(std::vector<Given> all) = 0;

    // The database's outbox (docs/reeve-actors-design.md, 8). Its rows have the mark of these shards. Under the writer: numbers above `carried` are
    // new, rows up to `delivered` may go, and `expect` says what the transaction is about to commit. When it has, `carry` hands on all up to there.
    virtual uint64_t carried() const = 0;
    virtual uint64_t delivered() const = 0;
    virtual void expect(uint64_t first, std::vector<Given> all) = 0;
    virtual void carry(uint64_t up_to) = 0;

    // The answer to the message with this number, sent by `go`.
    virtual Expected<Val> answer(Ctx& ctx, const std::function<Expected<void>(uint64_t call)>& go) = 0;
    virtual Expected<Val> ask(Ctx& ctx, const std::string& id, const std::string& from, const std::string& kind, const std::string& fn, std::span<const Val> args) = 0;
    virtual Expected<std::string> examine(Ctx& ctx, const std::string& id, bool would, const std::string& facts, const Actors::May& may) = 0;
    // `id`: of this one alone; none: of all of `module.actor`.
    virtual Expected<SqlRows> rows(Ctx& ctx, std::string_view module, std::string_view actor, std::string_view state, const std::vector<WantedColumn>& columns, const std::optional<std::string>& id) = 0;

    // New versions (docs/reeve-actors-design.md, 9). How many actors there are of a type, `module.actor@version`. `followed`: when
    // all have had those that they were told, which waits for the messages before.
    virtual Expected<std::map<std::string, uint64_t, std::less<>>> types(Ctx& ctx, bool followed) = 0;
    // What such a type is, by the texts that its actors run.
    virtual Expected<std::shared_ptr<const ActorKind>> kind(Run& run, const std::string& type) = 0;
    // The type that a kind of actors, `module.actor`, was told last; empty: not all of them were told one.
    virtual std::map<std::string, std::string, std::less<>> told() const = 0;
    // Under the writer, of a transaction that is about to commit; `tell` when it has. After that actors of these kinds are of these types before
    // they take a message; if a transaction that committed after it was faster, of its.
    using Types = std::map<std::string, std::string, std::less<>>;      // by kinds
    virtual uint64_t next_types() = 0;
    virtual void tell(uint64_t number, const Types& types) = 0;
};

// The types that the host's actors are to have by this catalog, where they were told another one, and those of the modules `changed` in any case.
Expected<ActorServer::Types> new_types(ActorServer& host, const SessionCatalog& cat, SessionState& st, const std::set<std::string>& changed);
// The host of the session's database, if it has actors.
Expected<std::shared_ptr<ActorServer>> host_if_any(Session& s);

// What it needs of the layer above: databases to run in.
struct Rooms {
    // One in memory (docs/reeve-actors-design.md, 2).
    std::function<Expected<std::unique_ptr<Bench>>()> bench;
    // A statement of this session, as a task's: `fn` ends transactions in it. Its role is the owner of the module.
    std::function<Expected<void>(Database& session, const std::string& module, const std::function<Expected<void>(Ctx&)>& fn)> run;
    std::function<std::shared_ptr<Interrupt>(Database& session)> interrupt;     // of its statements
    std::function<Expected<void>(Database& session, ActorServer& host)> resume;
};
Expected<std::shared_ptr<ActorHost>> open_server(const std::string& directory, const ActorHost::Settings& settings, Rooms rooms);

// The actors of a session's database, by its host.
std::unique_ptr<Actors> session_actors();

}
