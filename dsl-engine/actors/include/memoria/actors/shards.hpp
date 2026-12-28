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

// Shards of actors in a directory, and the threads that turn them (docs/actors-shard-design.md, 8): one
// for each CPU that the process may use, or as many as there are shards. An actor has one thread at a
// time, and never waits for another shard. All shards of a directory are in one file, and their commits
// share its flushes (docs/shared-device-design.md).

#pragma once

#include <memoria/actors/shard.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace memoria::actors {

// The CPUs that this process may use.
std::vector<int> usable_cpus();

class Shards {
public:
    struct Settings {
        // How many shards a new directory gets; 0: `per_cpu` for each CPU. One that is there keeps its number.
        size_t shards{};
        size_t per_cpu{1};
        size_t threads{};               // 0: one for each CPU, but no more than shards
        bool pin{true};                 // each to a CPU of its own
        // The first of the CPU heaps that the threads bind to, one each (memory::start_heaps(), which is the program's to call); -1: they allocate from the
        // global heap, whose counters all threads share, and many shards are no faster than a few.
        int heaps{-1};
        Shard::Settings shard{};        // of each; `index` and `shards` are given to them
        std::function<int64_t()> clock; // none: the system's, in milliseconds
    };
    // What went out of the actors, in a shard's thread, when it is durable. After a crash the last ones come again, with the numbers that they had:
    // (shard, number) is one message. It must not wait for these shards: of what is below only the calls with `then` are for it.
    using Out = std::function<void(uint64_t shard, const Shard::Out&)>;

    // `maker` is called in all threads.
    static Expected<std::unique_ptr<Shards>> open(const std::string& directory, const Settings& settings, Maker maker, Out out);
    ~Shards() noexcept;                 // what waits is told CLOSED; states are not written, as in a crash
    Shards(const Shards&) = delete;
    Shards& operator=(const Shards&) = delete;

    // Durable when they return, or when `then` is called, in a shard's thread. Those of one thread to one actor keep their order.
    Expected<uint64_t> make(std::string_view type);
    Expected<void> send(uint64_t actor, Bytes message);
    void make(std::string_view type, std::function<void(Expected<uint64_t>)> then);
    void send(uint64_t actor, Bytes message, std::function<void(Expected<void>)> then);

    // An actor's body, in its thread, after what it took; the call waits for it.
    Expected<void> look(uint64_t actor, std::function<void(Body&)> fn);
    // Waits till nobody has anything to do but wait for the time.
    void rest();
    // All states written, and the threads ended. What comes after is told CLOSED.
    Expected<void> stop();

    size_t size() const noexcept;
    size_t threads() const noexcept;
    // How often commits waited for a flush of the disk, two times each, and how many flushes were made for them.
    struct Flushes {
        uint64_t asked{}, made{};
    };
    Flushes flushes() const noexcept;
    struct Stats {
        Shard::Stats shard;
        uint64_t failed{};              // turns that were undone
        std::string why;                // the last of them
    };
    std::vector<Stats> stats();

private:
    struct Impl;
    explicit Shards(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

}
