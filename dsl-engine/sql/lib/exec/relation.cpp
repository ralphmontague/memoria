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

#include "relation.hpp"

#include <algorithm>

namespace memoria::sql {

Relation::Relation(std::span<const SqlType> types): types_(types.begin(), types.end()), set_(types) {}

Relation::Index& Relation::index_of(std::span<const uint32_t> cols, size_t upto)
{
    Index* ix = nullptr;
    for (size_t i = 0; i < indexes_.size(); i++) {
        if (std::ranges::equal(indexes_[i].cols, cols)) {
            ix = &indexes_[i];
            last_slot_ = i;
            break;
        }
    }
    if (!ix) {
        last_slot_ = indexes_.size();
        ix = &indexes_.emplace_back();
        ix->cols.assign(cols.begin(), cols.end());
    }
    if (ix->indexed < upto) catch_up(*ix, upto);
    return *ix;
}

void Relation::catch_up(Index& ix, size_t upto)
{
    const Rows& rows = set_.rows();
    Row key(ix.cols.size());
    for (size_t r = ix.indexed; r < upto; r++) {
        for (size_t i = 0; i < ix.cols.size(); i++) {
            key[i] = rows.cell(r, ix.cols[i]);
        }
        ix.index.insert(hash_values(key), uint32_t(r));
    }
    ix.indexed = upto;
}

Expected<void> Relation::compact()
{
    RowSet fresh(types_);
    std::vector<uint8_t> flags;
    const Rows& rows = set_.rows();
    Row t(types_.size());
    for (size_t r = 0; r < rows.size(); r++) {
        if (!present(r)) continue;
        rows.decode(r, t);
        LOGOS_TRY(auto x, fresh.find_or_insert(t));
        (void)x;
        flags.push_back(flags_[r]);
    }
    set_ = std::move(fresh);
    flags_ = std::move(flags);
    live_ = int64_t(flags_.size());
    for (auto& ix: indexes_) {
        ix.index.clear();
        ix.indexed = 0;
    }
    return {};
}

}
