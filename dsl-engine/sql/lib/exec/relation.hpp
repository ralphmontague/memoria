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

// A relation of Datalog on the core (docs/sql-engine-design.md, 5.5): a set of
// tuples in Writ batches, appended only, numbered in order of insertion; its
// indexes by column sets made on first use and caught up to the read window.

#pragma once

#include "../types/rows.hpp"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <span>
#include <vector>

namespace memoria::sql {

class Relation {
public:
    explicit Relation(std::span<const SqlType> types);

    // A row's flags: whether it is there, and whether it is given and not only derived.
    enum : uint8_t { PRESENT = 1, FACT = 2 };

    // Adds the tuple (a rule's or a fact's); false when it is there already. A row that
    // went is there again.
    Expected<bool> insert(RowRef t)
    {
        LOGOS_TRY(const uint32_t r, row_of(t));
        if (present(r)) return false;
        set_present(r, true);
        return true;
    }
    bool contains(RowRef t) const noexcept
    {
        const int64_t r = set_.find(t);
        return r >= 0 && present(size_t(r));
    }
    // The row of a tuple, made (with no flags) when absent.
    Expected<uint32_t> row_of(RowRef t)
    {
        LOGOS_TRY(auto r, set_.find_or_insert(t));
        if (r.second) flags_.push_back(0);
        return r.first;
    }

    uint8_t flags(size_t r) const noexcept { return flags_[r]; }
    bool present(size_t r) const noexcept { return flags_[r] & PRESENT; }
    void set_present(uint32_t r, bool on) noexcept
    {
        if (present(r) == on) return;
        flags_[r] ^= PRESENT;
        live_ += on ? 1 : -1;
    }
    void set_fact(uint32_t r, bool on) noexcept { flags_[r] = on ? uint8_t(flags_[r] | FACT) : uint8_t(flags_[r] & ~FACT); }

    // The tuples that are there, and the rows of those that went.
    size_t live() const noexcept { return size_t(live_); }
    size_t dead() const noexcept { return size() - live(); }
    // Rebuilt without the rows that went (row numbers change, indexes are remade).
    Expected<void> compact();

    size_t size() const noexcept { return set_.size(); }
    const Rows& rows() const noexcept { return set_.rows(); }
    const std::vector<SqlType>& types() const noexcept { return types_; }

    // The read window, set by the driver before each round: a read of the
    // relation sees the rows [0, hi), a read of its delta the rows [mark, hi).
    // Rows inserted during the round are at hi and after: no read sees them.
    size_t hi{};
    size_t mark{};

    // fn(row) for each row in [lo, hi) whose columns `cols` equal `key` (all of
    // [lo, hi) when `cols` is empty); stops when fn returns false (then false).
    // The index of `cols` is caught up to `hi` first, never past it: a read
    // in the round does not change an index another read walks.
    // Only rows that are there are seen.
    template <typename Fn>
    bool lookup(std::span<const uint32_t> cols, RowRef key, size_t lo, size_t hi_, Fn&& fn)
    {
        if (cols.empty()) {
            for (size_t r = lo; r < hi_; r++) {
                if (!present(r)) continue;
                if (!fn(uint32_t(r))) return false;
            }
            return true;
        }
        Index& ix = index_of(cols, hi_);
        return ix.index.each(hash_values(key), [&](uint32_t r) {
            if (r < lo || r >= hi_ || !present(r)) return true;
            for (size_t i = 0; i < cols.size(); i++) {
                if (!same(set_.rows().cell(r, cols[i]), key[i])) return true;
            }
            return fn(r);
        });
    }

    // The index of `cols`, caught up to `upto` (as lookup's).
    const RowIndex& index(std::span<const uint32_t> cols, size_t upto) { return index_of(cols, upto).index; }
    // The same by the index's number, which `slot_of` gives once (the JIT's).
    size_t slot_of(std::span<const uint32_t> cols) { index_of(cols, 0); return last_slot_; }
    bool is_slot(size_t slot, std::span<const uint32_t> cols) const noexcept { return slot < indexes_.size() && std::ranges::equal(indexes_[slot].cols, cols); }
    const RowIndex& index_at(size_t slot, size_t upto)
    {
        Index& ix = indexes_[slot];
        if (ix.indexed < upto) catch_up(ix, upto);
        return ix.index;
    }

private:
    struct Index {
        std::vector<uint32_t> cols;
        RowIndex index;
        size_t indexed{};
    };
    Index& index_of(std::span<const uint32_t> cols, size_t upto);
    void catch_up(Index& ix, size_t upto);
    size_t last_slot_{};

    std::vector<SqlType> types_;
    RowSet set_;
    std::vector<uint8_t> flags_;
    int64_t live_{};
    std::deque<Index> indexes_;   // stable: a read may make one while another walks one
};

}
