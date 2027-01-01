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

// Rows that a statement keeps to read them again (docs/query-core-design.md, 8): of a relation that several places read, and of
// an input of a subquery that is run for each row outside, found there by the values of some of its columns.

#include "exec.hpp"
#include "spill.hpp"

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace memoria::sql {

// In memory, past work_mem in a spill.
class KeptRows {
public:
    explicit KeptRows(std::span<const SqlType> types): codec_(types), rows_(types) {}

    Expected<void> append(RowRef r, Ctx& ctx);
    bool empty() const noexcept { return rows_.empty() && !spill_; }

    // A row and its place.
    using Each = std::function<Expected<bool>(uint64_t, RowRef)>;
    // All of them, till `f` wants no more; false then.
    Expected<bool> each(Ctx& ctx, const Each& f);
    Expected<bool> give_at(std::span<const std::pair<uint64_t, uint64_t>> at, Ctx& ctx, const Sink& sink);

    Ctx::WorkTable work_table() noexcept
    {
        return spill_ ? Ctx::WorkTable{nullptr, 0, 0, &*spill_, &codec_} : Ctx::WorkTable{&rows_, 0, rows_.size(), nullptr, nullptr};
    }

private:
    RowCodec codec_;
    Rows rows_;
    std::optional<SpillFile> spill_;
    std::string bytes_;
    uint32_t since_check_{};

    Expected<uint64_t> spill_row(RowRef r);
};

// What a PK::kept has in a statement.
struct KeptRead {
    bool run_before{};                                       // by a key: a run went by, and its rows were not kept
    std::shared_ptr<KeptRows> rows;
    bool indexed{}, too_large{};
    std::vector<std::pair<uint64_t, uint64_t>> at;           // (hash of the key, a row's place), sorted
};

Expected<bool> run_kept(const Plan& p, Ctx& ctx, const Sink& sink);

}
