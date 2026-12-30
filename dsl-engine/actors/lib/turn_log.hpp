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

// What a shard writes into its log (docs/shard-log-design.md, 2 and 4): turns, each with the calls since the one before, and what came of a turn if that
// does not follow from it.

#include <memoria/actors/body.hpp>
#include <memoria/circuit/packed.hpp>

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::actors::turn_log {

// The kinds of the log's entries.
constexpr uint8_t TURN = 1, OUTCOME = 2;

// Raised by hand when a turn does something else with the same entry.
// Those of version 2 have no callers, and are read too.
constexpr uint8_t VERSION = 3, VERSION_BEFORE = 2;

// All that a turn depends on besides the shard's rows and the calls.
struct Head {
    int64_t now{};
    uint64_t turn{}, follow{}, refused_kept{}, shards{};
    uint64_t before{};                  // a checksum of what the turn before it made, 0: not known. Another run of that one has the same
};

// The calls as they were made, in their order. Numbers of actors are those in the shard, but for LOSE and FORWARD.
enum class Is: uint8_t {
    OPENED = 1,         // the first of its entry
    RESERVE,            // number: how many
    MAKE,               // actor, text: the type
    UNMAKE,             // actor
    SEND,               // actor, bytes
    FOLLOW,             // text: the type
    BRING,              // actor
    LINK,               // actor: the shard, number: the last that was taken from there
    FORWARD,            // actor, text: the type or empty, bytes
    LOSE,               // actor, number: the time, text: why, bytes
    TAKEN,              // number
    FORGET,             // number
    CALLER,             // actor: the number of a new caller
    CALLED,             // actor: the caller, number: the call's; bytes: up to where it has the answers, and this one's
    CALLER_GONE         // actor: the caller
};

struct Call {
    Is is;
    uint64_t actor{}, number{};
    std::string_view text;
    std::span<const uint8_t> bytes;
};

class Calls {
public:
    Calls() { clear(); }
    void clear();
    void add(const Call& call);
    // An entry of what was added; valid till the next call here.
    std::span<const uint8_t> with(const Head& head);
    size_t bytes() const noexcept;          // without the head

private:
    circuit::PackWriter w_;
};

class Turn {
public:
    // UNSUPPORTED: of another version.
    static Expected<Turn> of(std::span<const uint8_t> bytes);

    Head head;
    // False at the end, or if the entry is damaged (ok()).
    bool next(Call& call);
    bool ok() const noexcept { return r_.ok; }

private:
    explicit Turn(circuit::PackReader r): r_(r) {}
    circuit::PackReader r_;
};

struct Step {
    uint64_t actor{}, number{};         // in the shard, in the actor's queue
    std::string why;
    bool operator==(const Step&) const = default;
};

struct Outcome {
    std::vector<Step> refused;          // these entries
    std::vector<Step> stopped;          // these actors, after they took the entry `number`

    bool empty() const noexcept { return refused.empty() && stopped.empty(); }
    static const Step* find(const std::vector<Step>& in, uint64_t actor, uint64_t number)
    {
        const auto it = std::ranges::find_if(in, [&](const Step& s) { return s.actor == actor && s.number == number; });
        return it == in.end() ? nullptr : &*it;
    }

    Bytes bytes() const;
    static Expected<Outcome> of(std::span<const uint8_t> bytes);
};

}
