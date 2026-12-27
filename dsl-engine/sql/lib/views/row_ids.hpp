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

// Which row of an incremental view's table holds which row of the circuit (docs/sql-datalog-views-design.md, 12
// and 17); and rows of 64-bit words, each with a number, hashed.

#pragma once

#include "state.hpp"

#include <memoria/flow/arrangement.hpp>
#include <memoria/flow/batch.hpp>

#include <algorithm>
#include <cstdint>
#include <optional>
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

// The rows of a view with their RIDs, sorted, as a table of the circuit's state: the RID is the last column.
class RowPlaces {
public:
    using Word = flow::Word;

    static Expected<RowPlaces> make(size_t columns)
    {
        LOGOS_TRY(auto rows, flow::Arrangement::make(columns + 1));
        return RowPlaces(columns, std::move(rows));
    }

    size_t size() const noexcept { return size_t(size_); }
    flow::Arrangement& rows() noexcept { return rows_; }
    // They were put in.
    void count()
    {
        size_ = 0;
        for (const auto& run: rows_.runs()) {
            for (size_t i = 0; i < run.rows.rows(); i++) {
                size_ += run.rows.weights()[i];
            }
        }
    }

    // As of the last `settle`.
    std::optional<int64_t> find(std::span<const Word> row) const
    {
        sums_.clear();
        for (const auto& run: rows_.runs()) {
            size_t lo = 0, hi = run.rows.rows();
            for (size_t c = 0; c < columns_ && lo < hi; c++) {
                const auto [from, to] = std::equal_range(run.rows.column(c) + lo, run.rows.column(c) + hi, row[c]);
                hi = size_t(to - run.rows.column(c));
                lo = size_t(from - run.rows.column(c));
            }
            for (; lo < hi; lo++) {
                const Word rid = run.rows.column(columns_)[lo];
                const auto at = std::ranges::find(sums_, rid, &std::pair<Word, int64_t>::first);
                (at == sums_.end() ? sums_.emplace_back(rid, 0) : *at).second += run.rows.weights()[lo];
            }
        }
        const auto is = std::ranges::find_if(sums_, [](const auto& s) { return s.second != 0; });
        return is == sums_.end() ? std::nullopt : std::optional(flow::int_of_word(is->first));
    }

    // The row came to the RID, or went from it.
    void change(std::span<const Word> row, int64_t rid, int sign)
    {
        cells_.insert(cells_.end(), row.begin(), row.end());
        cells_.push_back(flow::word_of_int(rid));
        signs_.push_back(sign);
        size_ += sign;
    }
    Expected<void> settle(const std::function<Expected<void>()>& poll = {})
    {
        if (signs_.empty()) {
            return {};
        }
        LOGOS_TRY(const auto sorted, views::SortedRows::of(columns_ + 1, cells_, signs_, poll));
        cells_.clear();
        signs_.clear();
        if (sorted.rows == 0) {
            return {};
        }
        LOGOS_TRY(const auto b, sorted.batch());
        return rows_.add(b.view());
    }

    size_t bytes() const noexcept { return (rows_.rows() * (columns_ + 2) + cells_.capacity() + signs_.capacity()) * sizeof(Word); }

private:
    RowPlaces(size_t columns, flow::Arrangement rows): columns_(columns), rows_(std::move(rows)) {}

    size_t columns_;
    int64_t size_{};
    flow::Arrangement rows_;
    std::vector<Word> cells_;                    // changes that wait
    std::vector<int64_t> signs_;
    mutable std::vector<std::pair<Word, int64_t>> sums_;
};

}
