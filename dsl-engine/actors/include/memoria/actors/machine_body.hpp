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

// An actor that is a rule machine (docs/actors-shard-design.md, 7): `circuit::Machine` of a type.

#pragma once

#include <memoria/actors/body.hpp>
#include <memoria/circuit/machine_state.hpp>

#include <map>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace memoria::actors {

using Value = std::variant<int64_t, uint64_t, double, std::string>;     // number, unsigned, float, symbol
using ValueRow = std::vector<Value>;

// A message: rows of an event. Each value has its kind with it.
Bytes message(std::string_view event, std::span<const ValueRow> rows);
struct Rows {
    std::string event;
    std::vector<ValueRow> rows;
};
Expected<Rows> read_message(std::span<const uint8_t> bytes);

class MachineKind {
public:
    struct Settings {
        // Actions that are messages: the rows of the action `first`, whose first attribute is an actor's number, go to that actor as its event
        // `second`, without it. All others go out of the shards as rows of the action's name.
        std::map<std::string, std::string> sends;
        size_t steps{1000};             // that one entry may take to come to rest
        circuit::Limits limits{};       // of each
        circuit::MachineState::Settings state{};
    };
    // INVALID_ARGUMENT: a name in `sends` that is no such action.
    static Expected<std::shared_ptr<const MachineKind>> make(std::shared_ptr<const circuit::MachineType> type, Settings settings);
    static Expected<std::unique_ptr<Body>> body(std::shared_ptr<const MachineKind> of, uint64_t actor);

    const std::shared_ptr<const circuit::MachineType>& type() const noexcept { return type_; }
    const Settings& settings() const noexcept { return settings_; }

private:
    MachineKind() = default;
    std::shared_ptr<const circuit::MachineType> type_;
    Settings settings_;
};

// The machine of such a body, to look into; none: it is another kind of body.
circuit::Machine* machine_of(Body& body) noexcept;

}
