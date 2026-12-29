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

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace memoria::actors {

class Shard {
public:
    // What the actors of several shards may take together.
    struct Memory {
        size_t most{};
        std::atomic<size_t> bytes{};
    };
    struct Settings {
        uint64_t index{};               // among the shards that send to one another
        uint64_t shards{1 << SHARD_BITS};   // how many those are: a message to one past them is refused
        uint64_t cache_mb{64};
        // An actor's state is written when it took so many entries, or bytes of them, since it last was.
        uint64_t keep_entries{256};
        uint64_t keep_bytes{64 << 10};
        size_t loaded{10'000};          // actors in memory, about: one that has work is never put out
        size_t memory{};                // what they may take, by Body::bytes(), about; 0: any
        std::shared_ptr<Memory> together;   // with others: while all of them take less than that, this one may take more than `memory`
        // One that was idle for a shorter time than this does not go for its size, by its bytes: to put it away and to bring it back is work for each
        // of its rows, and is to be a small part of the time. It is about 6 us a KB; 64 us a KB make that a tenth.
        std::chrono::nanoseconds stays{64};
        size_t turn{4096};              // entries taken in one turn
        size_t longest{1'000'000};      // entries that wait for one actor, before send() refuses more
        size_t follow{64};              // actors that a turn goes over to give them a new type
        size_t refused_kept{};          // the last ones stay, about so many; 0: all, till they are forgotten
        bool durable{true};             // each turn is on the disk when it returns
        bool two_flushes{};             // of the disk for each commit of the store (docs/oltp-single-flush-design.md, 4): damage of the last one is an error, not a loss()
        // A new shard gets a log (docs/shard-log-design.md): each turn is there first, and the store's commits are on the disk now and then. A shard
        // that was made keeps what it has, a log or none.
        bool log{};
        uint64_t log_cache_mb{8};
        uint64_t point_bytes{16 << 20}; // of the log, after which the store's commit is on the disk
        std::chrono::milliseconds point_time{10'000};   // or so long after the last one. The shards of a directory make theirs at different times
    };

    // The shard of this file; a new one, and the file, if it is not there. Its log is in a file beside it, `PATH.log`. INVALID_ARGUMENT: a store with something else in it.
    static Expected<std::unique_ptr<Shard>> open(const std::string& path, const Settings& settings, Maker maker);
    // The same on a device that it takes, a part of a shared one (docs/shared-device-design.md): `fresh`: a store is made there.
    // `log`: the device of its log, if it has one or is to have one.
    static Expected<std::unique_ptr<Shard>> open(store::BlockDevicePtr device, bool fresh, const Settings& settings, Maker maker, store::BlockDevicePtr log = {});
    ~Shard() noexcept;                  // as a crash does: what the last turn left is there; keep() makes the next open shorter
    Shard(const Shard&) = delete;
    Shard& operator=(const Shard&) = delete;

    // The next three are done when the next turn returns, and not at all if it fails.
    // A new actor; its number is never given again. The maker is asked at once whether it knows the type.
    Expected<uint64_t> make(std::string_view type);
    // `n` numbers that nobody else gets, the first of them; an actor is made under one of them later, or never.
    uint64_t reserve(uint64_t n) noexcept;
    Expected<void> make(std::string_view type, uint64_t actor);
    // The actor goes, with all it has and what waits for it.
    Expected<void> unmake(uint64_t actor);
    // NOT_FOUND: there is no such actor here; OUT_OF_SPACE: too much waits for it, unless this message is taken in any case.
    Expected<void> send(uint64_t actor, Bytes message, bool in_any_case = false);
    // From the next turn on actors of the type's kind are of this type. One that has another takes that as an entry (Body::follow) before the next
    // message that it is sent, and those that nobody writes to are given it by and by, some in each turn.
    void follow(std::string_view type);
    // The same for one actor now, so that a look() after the next turn meets the new one. Nothing, if there is no such actor.
    Expected<void> bring(uint64_t actor);
    // Whether some may not have been given it yet, or have not taken it.
    bool following() const noexcept;
    // The types of its actors, and how many each has; and the last ones that follow() was told, by kinds.
    const std::map<std::string, uint64_t, std::less<>>& types() const noexcept;
    std::map<std::string, std::string, std::less<>> told() const;
    // How many more send() takes for it. NOT_FOUND: there is no such actor here.
    Expected<uint64_t> room(uint64_t actor);
    Expected<std::string> type(uint64_t actor);
    // The same for a message that another shard sent, the `number`-th entry of what goes out of it. False: it was taken before. One that cannot be
    // taken is among the refused ones. With a type the actor is made first.
    Expected<bool> receive(uint64_t shard, uint64_t number, uint64_t actor, Bytes message, std::string_view type = {});
    // The last number that receive() had from there, as the last turn left it.
    uint64_t received(uint64_t shard) const noexcept;
    // Not for an actor here: it goes out as if one had sent it; its number among what goes out, if the next turn does not fail.
    uint64_t forward(uint64_t actor, Bytes message, std::string_view type = {});
    // One more for the refused ones.
    void lose(uint64_t actor, int64_t now, std::string_view why, std::span<const uint8_t> message);

    // Gives actors their entries, and writes what came of it, in one transaction. How many were taken. After an error nothing of this turn has been,
    // and the shard goes on from the last one: what was sent since then has to be sent again.
    // Not so a shard with a log. The turn may be in the log, and is done then when the shard is opened again. Until that is so, broken() says why, and
    // the shard does nothing more: CONFLICT.
    Expected<size_t> turn(int64_t now);
    const std::string& broken() const noexcept;     // empty: it is not
    // The entry of the turn that broke it, and whether the shard, opened again, has that turn: then all that was sent for it is there, and none else.
    uint64_t tried() const noexcept;
    bool has(uint64_t entry) const noexcept;
    uint64_t last() const noexcept;                 // the last entry that the log was known to have
    bool logged() const noexcept;                   // it has a log
    // What the log had lost when the shard was opened, and why; empty: nothing. Turns that others were told of may be among it. The same of the store of
    // a shard without a log: the open left its last commit. A log has the turns that its store lost.
    const std::string& loss() const noexcept;
    // Whether a turn would have something to do, but for the time. To cut off what was taken of what went out waits for a turn that has more to do.
    bool busy() const noexcept;
    // The nearest time that an actor waits for.
    std::optional<int64_t> wake() const noexcept;
    // The states of all actors in memory, now. CONFLICT: a turn has to come first, for what was sent and made since the last one.
    Expected<void> keep();
    // An actor as it is after the entries it took; it is loaded for that, and takes those that the store had. NOT_FOUND: there is no such actor here.
    // After another error it is as after a turn's.
    Expected<void> look(uint64_t actor, const std::function<void(Body&)>& fn);
    // All actors that the last turn left, their numbers and types, while `fn` says true.
    Expected<void> actors(const std::function<bool(uint64_t actor, std::string_view type)>& fn);

    // What went out, `to` another shard's actor or OUTSIDE: durable, in its order, from the entry after `after` on, while `fn` says true. It
    // stays until it is said to be taken, which the next turn writes.
    struct Out {
        uint64_t number, from, to;
        std::span<const uint8_t> bytes;
        std::string_view type;          // the receiver is to be made first; else empty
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
        uint64_t followed{};            // that went over to a new type
        uint64_t refused{};
        uint64_t run_again{};           // turns of the log, when the shard was opened
        // Of a shard with a log: turns of which it says what came of them; commits that are on the disk; the entries that the log has now.
        uint64_t outcomes{}, points{}, logged{};
        size_t loaded{};
        size_t bytes{};                 // of the bodies, as they tell it
    };
    Stats stats() const noexcept;

private:
    struct Impl;
    static Expected<std::unique_ptr<Shard>> start(std::unique_ptr<Impl> impl, const std::string& name, const std::function<Expected<store::BlockDevicePtr>(bool fresh)>& log);
    explicit Shard(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

}
