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

// Messages of actors (docs/reeve-actors-design.md): values of a program as bytes, all that they are
// kept, and what a body and its host say to one another.

#include "value.hpp"

#include <memoria/circuit/packed.hpp>

#include <cstdint>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace memoria::sql::reeve {

// A function, a set of rules and a relation are none: an error.
Expected<void> pack(const Val& v, circuit::PackWriter& to);
Expected<Val> unpack(circuit::PackReader& from);

Val actor_value(std::string id);

// To a body.
struct EventMessage {
    std::string to;                   // the actor's identifier: a wrong one is refused
    std::string from;                 // the module that sends it; empty: SQL
    std::string event;                // "new": the first one
    uint64_t call{};                  // who waits for the answer; 0: nobody
    std::vector<Val> args;
    std::string kind{};               // "shop.clerk", whose event it is; empty: that of any actor with an event of the name
};
struct EndedMessage {                 // of a try of an action
    uint64_t id{};
    uint64_t tries{};
    bool ok{};
    bool sure{};                      // an error, and what the action does did not happen
    std::string why;
};
using ToBody = std::variant<EventMessage, EndedMessage>;

// From a body, for its host.
struct SendMessage {
    EventMessage what;
};
struct ReplyMessage {
    uint64_t call{};
    Val value;
    std::string state{}, what{}, detail{}, hint{};     // of an error, if there is a state
};
struct TryMessage {
    uint64_t id{};
    uint64_t tries{};                 // this one's number, from 1
    std::string action, key;          // key: `action.id`
    int64_t until{};                  // 0: no end
    bool once{};                      // it may not begin twice
    std::vector<Val> args;
};
struct CancelMessage {
    uint64_t id{};
};
struct LostMessage {                  // nobody waited for the error
    std::string to, event, why;
    std::vector<Val> args;
};
struct QuestionMessage {              // after an open: does somebody make this try yet? If not, it has ended
    uint64_t id{};
    uint64_t tries{};
};
using FromBody = std::variant<SendMessage, ReplyMessage, TryMessage, CancelMessage, LostMessage, QuestionMessage>;

Expected<std::vector<uint8_t>> message(const ToBody& m);
Expected<ToBody> read_to_body(std::span<const uint8_t> bytes);
Expected<std::vector<uint8_t>> message(const FromBody& m);
Expected<FromBody> read_from_body(std::span<const uint8_t> bytes);

}
