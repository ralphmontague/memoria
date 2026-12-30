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

// A group's log on the disk (docs/raft-core-design.md, 7): it does the writes
// that the core asks for, and finds out at an open whether entries were lost.
// An OLTP store of its own. It is of the thread that opened it.

#include <memoria/replication/core.hpp>

#include <memoria/api/entry_log/entry_log_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/store/device/block_device.hpp>

#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace memoria::replication {

// Kinds of entries that are the core's; those below are the user's.
constexpr uint8_t KIND_MEMBERS = 254, KIND_BEGIN = 255;

// What Data points to: Message::data, Write::data, Core::propose().
struct Entries {
    struct One {
        std::span<const uint8_t> bytes;
        uint64_t txn{};                     // LogRecord's
        uint8_t kind{}, flags{};
    };
    std::vector<One> list;
    std::vector<uint8_t> owned;             // where the bytes are, some of them or all
    std::vector<Data> others;               // what keeps the rest
};

class Log {
public:
    struct Start {
        ServerID id{};
        // What the state has on its disk. A new group's: no entries, and its
        // first members; a server that is to be added to one knows none.
        State state;
        uint64_t cache_mb{64};
        bool taken{};                       // the state came from another server: it is no loss that the log ends before it
    };

    // `fresh`: a store is made there. With entries in the state, all
    // servers of the group begin from that one; a server whose log is gone is not to be opened
    // so, it is another server. CORRUPT_DATA: what this server has
    // promised can't be read. It can't be in the group any more, and has to
    // be added as another one.
    static Expected<std::unique_ptr<Log>> open(store::BlockDevicePtr device, bool fresh, const Start& start);
    ~Log() noexcept;

    // For the core; its number and seed are the caller's.
    const Opening& opening() const noexcept { return opening_; }
    // What was lost and why; empty: nothing.
    const std::string& loss() const noexcept { return loss_; }

    // In one commit, durable when it returns; then Core::written() of the last
    // one. After an error the log has to be opened again, and refuses all
    // that is to be written: CONFLICT.
    // `drop_before`: as the function below, in the same commit; 0: nothing goes.
    Expected<void> perform(std::span<const Write> writes, uint64_t drop_before = 0);

    // The entries from .. to - 1, also those of the core. `asked`: writes that
    // are not performed yet; a leader's ENTRIES go out before them.
    // CORRUPT_DATA: a server that needs these takes the state instead, if they
    // are of those that the state has.
    Expected<std::shared_ptr<const Entries>> read(uint64_t from, uint64_t to, std::span<const Write> asked = {}) const;
    // They are no longer needed: a state has them.
    Expected<void> drop_before(uint64_t index);

    uint64_t begin() const noexcept { return table_.begin; }
    uint64_t end() const noexcept { return table_.end; }
    uint64_t blocks() const noexcept { return table_.blocks(); }
    // The first entry that begins in the log's last blocks: so few of them
    // that they have `bytes`, all of them where they have less. Asked with
    // the same `bytes` each time it looks at the new blocks only.
    uint64_t last(uint64_t bytes) noexcept;

private:
    using Store = IOLTPStore<CoreApiProfile>;

    SharedPtr<Store> store_;
    Opening opening_;
    std::string loss_, broken_;             // broken_: the error after which nothing is written
    LogTable table_;
    struct Last { uint64_t from{}, to{}, bytes{}; } last_;      // last(): the blocks from .. to - 1, all finished, have so many
    uint64_t number_{};                     // of the container: another one after a log that could not be read
    Kept kept_;

    Log() = default;
    Expected<void> make(const Start& start);
    Expected<void> find(const Start& start);
    template <typename Fn> Expected<void> change(Fn&& fn);
    Expected<void> check(uint64_t from, uint64_t& good) const;
    uint64_t term_at(uint64_t index) const;
};

// Kept as bytes, and back. CORRUPT_DATA.
std::vector<uint8_t> to_bytes(const Kept& kept);
Expected<Kept> kept_of(std::span<const uint8_t> bytes);

}
