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

// The actors of a test (docs/reeve-actors-design.md, 7): they live in memory as long as it runs,
// and their clock goes when the test says so.

#include "actor_body.hpp"
#include "services.hpp"
#include "vm.hpp"

#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace memoria::sql::reeve {

class ActorWorld final: public Actors {
public:
    ActorWorld() = default;
    ~ActorWorld() override = default;

    Expected<Val> make(Run& by, std::shared_ptr<const Program> p, int actor, std::vector<Val> args) override;
    Expected<Val> upgraded(Run& by, std::shared_ptr<const Program> p, int actor, Val had) override;
    Expected<void> send(Run& by, EventMessage m) override;
    Expected<Val> call(Run& by, EventMessage m) override;
    Expected<Val> ask(Run& by, const std::string& actor, const std::string& from, const std::string& kind, const std::string& fn, std::vector<Val> args) override;
    Expected<void> pass(Run& by, int64_t until) override;
    void stub(const std::string& service, const std::string& fn, Val with) override { stubs_[{service, fn}] = std::move(with); }
    Expected<Val> service(Run& by, const std::string& service, const Val& of, const std::string& fn, std::vector<Val> args) override;
    void wrong(const Error& e) override;
    uint64_t sent() override { return last_mail_; }
    void take_back(uint64_t mark) override;
    Expected<SqlRows> rows(Ctx& ctx, std::string_view module, std::string_view actor, std::string_view state, const std::optional<std::string>& id) override;
    Expected<std::string> examine(Ctx& ctx, const std::string& id, bool would, const std::string& facts, const May& may) override;

    static constexpr size_t MostMessages = 100000;     // without the clock's going on

private:
    struct One {
        std::shared_ptr<ActorBench> bench;
        std::unique_ptr<ActorBody> body;
        uint64_t entries{};
    };
    struct Mail {
        uint64_t number;
        std::string to;
        std::vector<uint8_t> bytes;
    };
    struct Try {
        std::string actor;
        TryMessage what;
    };
    std::map<std::pair<std::string, std::string>, std::shared_ptr<ActorBench>> benches_;   // by module and actor
    std::map<std::string, One> actors_;
    std::deque<Mail> mail_;
    std::deque<Try> tries_;
    std::map<std::pair<std::string, std::string>, Val> stubs_;
    uint64_t last_mail_{}, calls_{}, made_{};
    std::map<uint64_t, Val> replies_;
    int64_t clock_{INT64_MIN};
    // What a stub's call came to, noted for an action's.
    Expected<Val> stubbed(Run& by, Stubbed r);
    std::optional<Error> wrong_;      // of the test itself, met by an action

    int64_t clock(Run& by);
    One* find(const std::string& id);
    Expected<std::pair<std::string, One>> one(Run& by, const std::shared_ptr<const Program>& p, int actor);     // with its identifier
    Expected<void> entry(Run& by, const std::string& id, One& a, std::span<const uint8_t> bytes, bool tick);
    Expected<void> went_out(const std::string& id, const std::vector<actors::Message>& out);
    Expected<void> post(const std::string& to, const ToBody& m);
    Expected<void> deliver(Run& by);
    Expected<void> act(Run& by, Try t);
};

// A world while it stands: of a test, of `reeve_try`.
class ActorsHere {
public:
    ActorsHere(Session& s, Ctx& ctx);
    ~ActorsHere();
    ActorsHere(const ActorsHere&) = delete;
    ActorsHere& operator=(const ActorsHere&) = delete;

private:
    ActorWorld world_;
    SessionState& state_;
    Ctx& ctx_;
    Actors* const was_;
    const int64_t now_, stmt_now_;
};

}
