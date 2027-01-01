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

// Where the rows with a key are (docs/query-core-design.md, QC2c): the pairs (hash of the key, a row's place), sorted. An
// index that a statement makes for itself, of a table or of rows that it keeps. In memory, past work_mem in a spill.

#include "exec.hpp"
#include "spill.hpp"

#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace memoria::sql {

class Places {
public:
    using At = std::pair<uint64_t, uint64_t>;

    // `rows`: how many are to come, if that is known.
    void expect(uint64_t rows, const Ctx& ctx);
    Expected<void> add(uint64_t hash, uint64_t place, Ctx& ctx);
    // After the last one, and before the first find().
    Expected<void> made(Ctx& ctx);
    // The places of the hash, in their order, into `out`.
    Expected<void> find(uint64_t hash, std::vector<uint64_t>& out);

    bool spilled() const noexcept { return bool(all_); }

private:
    // Of the pairs in a spill the hash of each Step-th is in memory: 8 bytes for 2 KB.
    static constexpr size_t Step = 128;

    std::vector<At> at_;                            // those in memory; with runs_ the last of them
    std::vector<std::unique_ptr<SpillCtr>> runs_;   // sorted, as many as memory holds each
    std::unique_ptr<SpillCtr> all_;
    uint64_t size_{};                               // of all_, in pairs
    std::vector<uint64_t> steps_;

    static size_t most(const Ctx& ctx) noexcept;
    Expected<void> run(Ctx& ctx);
};

}
