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

// What a running program asks of the actor that it is in, and of who has the actors
// (docs/reeve-actors-design.md, 1).

#include "actor_message.hpp"
#include "value.hpp"

#include "../exec/exec.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace memoria::sql::reeve {

class Run;

// Whoever messages are given to. What was sent after a mark, and has not gone, is taken back.
class Sends {
public:
    virtual uint64_t sent() = 0;
    virtual void take_back(uint64_t mark) = 0;

protected:
    ~Sends() = default;
};

// A handler's.
class StepHost: public Sends {
public:
    virtual ~StepHost() = default;
    bool reading{};                   // `ask`: it changes nothing
    virtual const std::string& self() const = 0;
    virtual Expected<void> wrote() = 0;      // a statement of SQL that writes has run
    virtual Expected<Val> next_id() = 0;
    virtual Expected<void> reply(Val v) = 0;
    virtual Expected<void> order(Run& by, int fn, std::vector<Val> args) = 0;
    virtual Expected<void> cancel(Run& by, int fn, const std::vector<std::optional<Val>>& args) = 0;
    virtual Expected<void> send(EventMessage m) = 0;
};

// An action's try.
struct ActionRun {
    std::string self, key;
    bool wrote{};                     // a statement of it was committed
    bool answered{};                  // a service gave it a result
    bool unsure{};                    // one may have, and nobody knows
    size_t open{};                    // streams that have not ended: likewise
    bool nothing_done() const noexcept { return !wrote && !answered && !unsure && !open; }
};

// For who is outside of a step.
class Actors: public Sends {
public:
    virtual ~Actors() = default;
    virtual Expected<Val> make(Run& by, std::shared_ptr<const Program> p, int actor, std::vector<Val> args) = 0;
    // One that a former version had, with these rows of states that do not fit this one: `@{state: @[@{column: value}]}`. A test's.
    virtual Expected<Val> upgraded(Run& by, std::shared_ptr<const Program> p, int actor, Val had) = 0;
    virtual Expected<void> send(Run& by, EventMessage m) = 0;
    virtual Expected<Val> call(Run& by, EventMessage m) = 0;
    virtual Expected<Val> ask(Run& by, const std::string& actor, const std::string& from, const std::string& kind, const std::string& fn, std::vector<Val> args) = 0;
    virtual Expected<void> pass(Run& by, int64_t until) = 0;
    virtual void stub(const std::string& service, const std::string& fn, Val with) = 0;
    // `of`: an object that the service gave; null: the service itself.
    virtual Expected<Val> service(Run& by, const std::string& service, const Val& of, const std::string& fn, std::vector<Val> args) = 0;
    // A stub has done what its service cannot: the test's error, though an action takes it for one of its own.
    virtual void wrong(const Error&) {}
    // The rows of a `pub state`, the actor's identifier first; `id`: of this one alone.
    virtual Expected<SqlRows> rows(Ctx& ctx, std::string_view module, std::string_view actor, std::string_view state, const std::optional<std::string>& id) = 0;
    // ActorBody::why, or `would`. `may` says whether who asks may know all of the module's actors.
    using May = std::function<Expected<void>(const std::string& module)>;
    virtual Expected<std::string> examine(Ctx& ctx, const std::string& id, bool would, const std::string& facts, const May& may) = 0;
};

}
