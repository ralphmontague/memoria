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

// What an actor is, for the shard that it lives in (docs/actors-shard-design.md, 7).

#pragma once

#include <memoria/circuit/shelf.hpp>
#include <memoria/core/error.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace memoria::actors {

using Bytes = std::vector<uint8_t>;

// An actor's number: the shard that it lives in, and its number there.
constexpr int SHARD_BITS = 16, NUMBER_BITS = 64 - SHARD_BITS;
constexpr uint64_t actor_of(uint64_t shard, uint64_t number) noexcept { return shard << NUMBER_BITS | number; }
constexpr uint64_t shard_of(uint64_t actor) noexcept { return actor >> NUMBER_BITS; }
constexpr uint64_t number_of(uint64_t actor) noexcept { return actor & ((uint64_t{1} << NUMBER_BITS) - 1); }

// Whoever is no actor: what is sent to it goes out of the shards.
constexpr uint64_t OUTSIDE = 0;
// Nobody either: what is sent to it stays among the shard's refused messages.
constexpr uint64_t LOST = 1;

struct Entry {
    uint64_t number;                    // in the actor's queue; one that was refused is missing
    int64_t time;                       // not less than that of the one before
    bool tick;                          // no message: a time has come that wake() told; an entry before this one may have changed it since
    std::span<const uint8_t> bytes;     // till take() returns
    bool opened{};                      // no message: the shard was opened, and the body asks()
    bool again{};                       // it was here before the shard was opened, or before a failure: a body may have taken it already
};

struct Message {
    uint64_t to;
    Bytes bytes;
};

// It does the same with the same entries, whenever and wherever it is given them: it asks nobody else, no clock and no chance.
class Body {
public:
    virtual ~Body() noexcept = default;

    // Its state from its part of the store; false: there is none, and it is a new one. Called once, before anything else.
    virtual Expected<bool> open(circuit::Shelf& shelf) = 0;
    // The next entry. What it sends goes into `out`. After an error the body is of no use, and is made again without this entry.
    // CLOSED, here and of open() and follow(): whoever has the shard ends, and the body was stopped. It is no failure of the entry's: the turn
    // comes to nothing, and what was in the store waits there.
    virtual Expected<void> take(const Entry& entry, std::vector<Message>& out) = 0;
    // Instead of open(), and the entry is that: it goes on where `before`, a body of the actor's former type, is now. False: it does not, and
    // `before` stays the actor's body; `out` has what there is to say of it. The first write() after it has the shelf empty.
    virtual Expected<bool> follow(Body& before, const Entry& entry, std::vector<Message>& out)
    {
        (void)before, (void)entry, (void)out;
        return make_error(ErrorCode::UNSUPPORTED, "actors of this type take over nothing from those of another");
    }
    // When it wants an entry without a message.
    virtual std::optional<int64_t> wake() const = 0;
    // The memory that it takes, about: asked after each piece of its queue, so it is not to be counted row by row (Shard::Settings::memory).
    virtual size_t bytes() const { return 0; }
    // Whether it wants an entry after the shard is opened again: it waits for something that the end of the process may have taken.
    virtual bool asks() const { return false; }
    // A question from outside, which changes nothing (Shards::ask()); in bytes, since it may come from another server.
    virtual Expected<Bytes> answer(std::span<const uint8_t> question)
    {
        (void)question;
        return make_error(ErrorCode::UNSUPPORTED, "actors of this type answer no questions");
    }
    // Its state as it is now, in the transaction that is about to be, and how that ended.
    virtual Expected<void> write(circuit::Shelf& shelf) = 0;
    virtual void done(bool committed) noexcept = 0;
};

// Types that are versions of one kind are called `kind@version`.
constexpr std::string_view kind_of(std::string_view type) noexcept { return type.substr(0, type.rfind('@')); }

// Makes the body of an actor of this type.
using Maker = std::function<Expected<std::unique_ptr<Body>>(std::string_view type, uint64_t actor)>;

}
