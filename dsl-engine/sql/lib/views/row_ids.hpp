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

// Rows of 64-bit words, each with a RID: which row of an incremental view's table holds which
// row of the circuit (docs/sql-datalog-views-design.md, 12).

#pragma once

#include <memoria/flow/batch.hpp>

#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

namespace memoria::sql {

class RowIds {
public:
    using Word = flow::Word;

    explicit RowIds(size_t columns): columns_(columns) {}

    size_t size() const noexcept { return size_; }

    static uint64_t hash(std::span<const Word> row) noexcept
    {
        uint64_t h = 0x9e3779b97f4a7c15u;
        for (const Word w: row) {
            h = (h ^ uint64_t(w)) * 0xff51afd7ed558ccdu;
            h ^= h >> 32;
        }
        return h;
    }

    int64_t* find(std::span<const Word> row) noexcept
    {
        const size_t s = slot_of(row, hash(row));
        return s == NONE || slots_[s] == FREE ? nullptr : &rids_[slots_[s]];
    }

    // The row's RID set; whether it is a new row.
    bool put(std::span<const Word> row, int64_t rid)
    {
        if ((size_ + 1) * 2 > slots_.size()) {
            rehash(std::max<size_t>(64, slots_.size() * 2));
        }
        const uint64_t h = hash(row);
        const size_t s = slot_of(row, h);
        if (slots_[s] != FREE) {
            rids_[slots_[s]] = rid;
            return false;
        }
        uint32_t at = 0;
        if (!free_.empty()) {
            at = free_.back();
            free_.pop_back();
        }
        else {
            at = uint32_t(rids_.size());
            rids_.push_back(0);
            hashes_.push_back(0);
            cells_.resize(cells_.size() + columns_);
        }
        std::ranges::copy(row, cells_.begin() + ptrdiff_t(at * columns_));
        rids_[at] = rid;
        hashes_[at] = h;
        slots_[s] = at;
        size_++;
        return true;
    }

    // The row's RID, the row gone; 0: there is no such row.
    int64_t take(std::span<const Word> row)
    {
        size_t s = slot_of(row, hash(row));
        if (s == NONE || slots_[s] == FREE) {
            return 0;
        }
        const uint32_t at = slots_[s];
        const int64_t rid = rids_[at];
        rids_[at] = GONE;
        free_.push_back(at);
        size_--;
        // Those after it that are not in their own places move up.
        const size_t mask = slots_.size() - 1;
        for (size_t next = (s + 1) & mask; slots_[next] != FREE; next = (next + 1) & mask) {
            const size_t home = hashes_[slots_[next]] & mask;
            if (((next - home) & mask) >= ((next - s) & mask)) {
                slots_[s] = slots_[next];
                s = next;
            }
        }
        slots_[s] = FREE;
        return rid;
    }

    template <typename Fn>
    void each(Fn&& fn)
    {
        for (size_t i = 0; i < rids_.size(); i++) {
            if (rids_[i] != GONE) {
                fn(std::span<const Word>(cells_).subspan(i * columns_, columns_), rids_[i]);
            }
        }
    }

    size_t bytes() const noexcept
    {
        return cells_.capacity() * sizeof(Word) + rids_.capacity() * sizeof(int64_t) + hashes_.capacity() * sizeof(uint64_t)
               + (slots_.capacity() + free_.capacity()) * sizeof(uint32_t);
    }

private:
    static constexpr uint32_t FREE = ~uint32_t{0};
    static constexpr size_t NONE = ~size_t{0};
    static constexpr int64_t GONE = INT64_MIN;

    // The slot of the row, or the free one where it would be; NONE: there are no slots.
    size_t slot_of(std::span<const Word> row, uint64_t h) const noexcept
    {
        if (slots_.empty()) {
            return NONE;
        }
        const size_t mask = slots_.size() - 1;
        for (size_t s = h & mask;; s = (s + 1) & mask) {
            const uint32_t at = slots_[s];
            if (at == FREE || (hashes_[at] == h && std::ranges::equal(row, std::span<const Word>(cells_).subspan(at * columns_, columns_)))) {
                return s;
            }
        }
    }

    void rehash(size_t n)
    {
        slots_.assign(n, FREE);
        for (size_t i = 0; i < rids_.size(); i++) {
            if (rids_[i] == GONE) {
                continue;
            }
            size_t s = hashes_[i] & (n - 1);
            while (slots_[s] != FREE) {
                s = (s + 1) & (n - 1);
            }
            slots_[s] = uint32_t(i);
        }
    }

    size_t columns_;
    size_t size_{};
    std::vector<Word> cells_;
    std::vector<int64_t> rids_;
    std::vector<uint64_t> hashes_;
    std::vector<uint32_t> free_, slots_;     // open addressing, a power of two, at most half full
};

}
