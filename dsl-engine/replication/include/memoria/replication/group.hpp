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

// A group of one server (docs/shard-log-design.md, 8): its core and its log.
// Whoever has a state keeps in it what it has of the log. It is of the thread
// that opened it.

#include <memoria/replication/log.hpp>

#include <memory>
#include <optional>
#include <string>

namespace memoria::replication {

class Group {
public:
    struct Settings {
        ServerID id{1};
        uint64_t cache_mb{16};
    };
    struct Entry {
        uint64_t index{};
        uint8_t kind{};                     // the user's, below KIND_MEMBERS
        std::span<const uint8_t> bytes;     // till the next call
    };

    // The state of a new group.
    static State first_state(const Settings& settings);

    // `state`: what the state's store has on its disk. The server leads when
    // this returns. For the errors and `fresh` see Log::open().
    static Expected<std::unique_ptr<Group>> open(store::BlockDevicePtr device, bool fresh, const State& state, const Settings& settings);
    ~Group() noexcept;

    // The next entry that the state does not have; none: it has all. peek()
    // gives the one after it as well.
    Expected<std::optional<Entry>> next();
    Expected<std::optional<Entry>> peek();

    // A new entry, when the state has all others. It is confirmed when this
    // returns. After an error nobody knows whether it is in the log: the group
    // is of no use, and is to be opened again with the state's last point.
    Expected<uint64_t> add(uint8_t kind, std::span<const uint8_t> bytes);

    // With all that next() and add() gave. It belongs into the commit that has
    // what came of them.
    State state() const;
    // The state's store has this one on its disk. The entries before the last
    // point but one go with the next add().
    void point(const State& state) noexcept;

    const std::string& loss() const noexcept { return log_->loss(); }
    uint64_t begin() const noexcept { return log_->begin(); }
    uint64_t end() const noexcept { return log_->end(); }

private:
    Group() = default;
    Expected<void> work();
    Expected<const Entries::One*> at(uint64_t index);
    Expected<std::optional<Entry>> after(uint64_t& index);

    std::unique_ptr<Log> log_;
    std::optional<Core> core_;
    uint64_t confirmed_{}, has_{};          // has_: the state, with what it was given
    uint64_t point_{}, drop_{};             // the last point; the entry the log may begin with, 0: no new one
    std::shared_ptr<const Entries> read_;   // some of them, from read_from_ on
    uint64_t read_from_{};
};

}
