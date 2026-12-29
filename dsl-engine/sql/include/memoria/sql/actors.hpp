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

// The actors of a database (docs/reeve-actors-design.md, 8): its modules' actors in shards of
// their own, in a directory beside it. A session reaches them through ServerHooks::actors.
// Whoever has the host runs their actions, on threads and in sessions of its own.

#include <memoria/core/error.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace memoria::sql {

class Database;

class ActorHost {
public:
    struct Settings {
        size_t shards{};                    // of a new directory; 0: one for each CPU
        size_t threads{};                   // 0: one for each CPU, no more than shards
        bool pin{true};
        std::vector<int> cpus;              // none: those that the calling thread may use
        bool durable{true};
        bool two_flushes{};                 // Database::set_commit_flushes(2) for the shards
        uint64_t cache_mb{16};              // a shard's
        size_t memory_mb{1024};             // of all actors that are awake, about; those idle longest sleep. 0: any
        uint64_t longest{1'000'000};        // messages that wait for one actor
        std::function<int64_t()> clock;     // none: the system's, in milliseconds since 1970
        std::chrono::milliseconds step_limit{10'000};       // how long a step may take before it is refused; 0: as long as it wants
    };
    // Whether there are actors in the directory.
    static bool there(const std::string& directory);
    static Expected<std::shared_ptr<ActorHost>> open(const std::string& directory, const Settings& settings);
    virtual ~ActorHost() = default;
    // What the database's transactions sent and the shards may not have: once after the open, before a session gets the host.
    virtual Expected<void> resume(Database& session) = 0;

    // A try of an action.
    class Action;
    // The next one, waited for by the calling fiber; null: the host has been stopped.
    virtual std::shared_ptr<Action> next() = 0;
    virtual size_t waiting() const = 0;     // how many could be had without it
    // The mark of these shards: the identifier of an actor and it are a `Ref` (sql/module_service.hpp). Not 0.
    virtual uint64_t mark() const = 0;
    // Runs it in a session of the database that nothing else uses, and tells the actor how it ended. The session takes the role of the module's owner.
    virtual void run(Database& session, const std::shared_ptr<Action>& action) = 0;

    // Messages that came to nothing, the last ones of each shard, by their times.
    struct Refused {
        int64_t time{};                     // milliseconds since 1970
        std::string module;                 // empty: it is not known
        std::string actor, event;
        std::string arguments;              // JSON
        std::string why;
    };
    virtual Expected<std::vector<Refused>> refused() = 0;

    // The shards whose stores left their last commits at the open, and why (Database::dropped_point()).
    virtual std::vector<std::pair<size_t, std::string>> dropped_points() const = 0;

    // Waits till the actors have nothing to do but wait for the time, or for their actions.
    virtual void rest() = 0;
    // The end begins: no more actions, those that run meet an error at their next statement, and a step that runs yet a second later is ended.
    virtual void end_actions() = 0;
    // The actors' states written, their threads ended. Nobody may be in run() then.
    virtual Expected<void> stop() = 0;
};

}
