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


// The way from a directory of shards to its copies on other servers (docs/shard-copies-design.md, 4).

#pragma once

#include <memoria/replication/core.hpp>

#include <cstdint>
#include <functional>
#include <vector>

namespace memoria::actors {

class Links {
public:
    // What came for a shard from another server's; in any thread.
    using Take = std::function<void(uint64_t shard, replication::Message)>;

    // Likewise, what tell() was given there.
    using Hear = std::function<void(uint64_t from, uint64_t shard, std::vector<uint8_t> note)>;

    virtual ~Links() = default;
    virtual Expected<void> start(Take take, Hear hear) = 0;
    // To the server Message::to, in a shard's thread, which does not wait here. It may be lost, come late or twice; what is sent before
    // start() or after stop() is.
    virtual void send(uint64_t shard, replication::Message message) = 0;
    // Likewise, to the shard's copy on the server `to`: calls, answers and messages between shards, which nobody reads on the way. What one shard's
    // thread sends to one shard there keeps its order, but for what is lost.
    virtual void tell(uint64_t to, uint64_t shard, std::vector<uint8_t> note) = 0;
    // Nothing is taken any more when it returns.
    virtual void stop() noexcept = 0;
};

}
