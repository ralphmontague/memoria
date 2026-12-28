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

// Actors in a store (docs/actors-shard-design.md): each has a queue that others write at the tail and it
// alone reads from the head, and a state that is written now and then. The queue is the record in
// between: after a crash the state is that of the store and the entries after it.
//
// It is of the thread that opened it, as its store is, and has none of its own.

#pragma once

#include <memoria/actors/body.hpp>
#include <memoria/store/device/block_device.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace memoria::actors {

class Shard {
public:
    struct Settings {
        uint64_t index{};               // among the shards that send to one another
        uint64_t shards{1 << SHARD_BITS};   // how many those are: a message to one past them is refused
        uint64_t cache_mb{64};
        // An actor's state is written when it took so many entries, or bytes of them, since it last was.
        uint64_t keep_entries{256};
        uint64_t keep_bytes{64 << 10};
        size_t loaded{10'000};          // actors in memory, about: one that has work is never put out
        size_t turn{4096};              // entries taken in one turn
        size_t longest{1'000'000};      // entries that wait for one actor, before send() refuses more
        bool durable{true};             // each turn is on the disk when it returns
    };

    // The shard of this file; a new one, and the file, if it is not there. INVALID_ARGUMENT: a store with something else in it.
    static Expected<std::unique_ptr<Shard>> open(const std::string& path, const Settings& settings, Maker maker);
    // The same on a device that it takes, a part of a shared one (docs/shared-device-design.md): `fresh`: a store is made there.
    static Expected<std::unique_ptr<Shard>> open(store::BlockDevicePtr device, bool fresh, const Settings& settings, Maker maker);
    ~Shard() noexcept;                  // as a crash does: what the last turn left is there; keep() makes the next open shorter
    Shard(const Shard&) = delete;
    Shard& operator=(const Shard&) = delete;

    // The next three are done when the next turn returns, and not at all if it fails.
    // A new actor; its number is never given again. The maker is asked at once whether it knows the type.
    Expected<uint64_t> make(std::string_view type);
    // The actor goes, with all it has and what waits for it.
    Expected<void> unmake(uint64_t actor);
    // NOT_FOUND: there is no such actor here; OUT_OF_SPACE: too much waits for it.
    Expected<void> send(uint64_t actor, Bytes message);
    // The same for a message that another shard sent, the `number`-th entry of what goes out of it. False: it was taken before. One that cannot be
    // taken is among the refused ones.
    Expected<bool> receive(uint64_t shard, uint64_t number, uint64_t actor, Bytes message);

    // Gives actors their entries, and writes what came of it, in one transaction. How many were taken. After an error nothing of this turn has been,
    // and the shard goes on from the last one: what was sent since then has to be sent again.
    Expected<size_t> turn(int64_t now);
    // Whether a turn would have something to do, but for the time. To cut off what was taken of what went out waits for a turn that has more to do.
    bool busy() const noexcept;
    // The nearest time that an actor waits for.
    std::optional<int64_t> wake() const noexcept;
    // The states of all actors in memory, now.
    Expected<void> keep();
    // An actor as it is after the entries it took; it is loaded for that, and takes those that the store had. NOT_FOUND: there is no such actor here.
    // After another error it is as after a turn's.
    Expected<void> look(uint64_t actor, const std::function<void(Body&)>& fn);

    // What went out, `to` another shard's actor or OUTSIDE: durable, in its order, from the entry after `after` on, while `fn` says true. It
    // stays until it is said to be taken, which the next turn writes.
    struct Out {
        uint64_t number, from, to;
        std::span<const uint8_t> bytes;
    };
    Expected<void> outgoing(uint64_t after, const std::function<bool(const Out&)>& fn);
    void taken(uint64_t up_to) noexcept;

    // Entries that failed, and messages to nobody, with the reason; those that were forgotten come again only after a crash.
    struct Refused {
        uint64_t number, actor, entry;  // entry 0: it never was one
        int64_t time;
        std::string_view why;
        std::span<const uint8_t> bytes;
    };
    Expected<void> refused(const std::function<bool(const Refused&)>& fn);
    void forget_refused(uint64_t up_to) noexcept;
    // Actors in memory whose state could not be read. They take nothing till the shard is opened again.
    std::vector<std::pair<uint64_t, std::string>> stuck() const;

    struct Stats {
        uint64_t turns{}, commits{};
        uint64_t taken{}, again{};      // entries, and those of them that were made again after an open or a load
        uint64_t loads{}, states{};     // bodies made, states written
        uint64_t refused{};
        size_t loaded{};
    };
    Stats stats() const noexcept;

private:
    struct Impl;
    static Expected<std::unique_ptr<Shard>> start(std::unique_ptr<Impl> impl, const std::string& name);
    explicit Shard(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

}
