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

// The operators behind the nodes: they choose rows (selections of 32-bit row numbers), then
// gather a column at a time.

#pragma once

#include "spare_sorts.hpp"

#include <memoria/flow/node.hpp>
#include <memoria/flow/spare.hpp>

#include <algorithm>
#include <vector>

namespace memoria::flow {

inline void gather(Word* dst, const Word* src, const uint32_t* rows, size_t n) noexcept
{
    for (size_t i = 0; i < n; i++) {
        dst[i] = src[rows[i]];
    }
}

// Rows of several batches in sorted order, consolidated.
class Sorter {
public:
    explicit Sorter(size_t columns): k_(columns), cols_(columns) {}
    Sorter(Sorter&&) = delete;
    ~Sorter() noexcept { clear(); }

    // What it finds is there till `clear`.
    Expected<void> run(std::span<const BatchView> in);
    size_t rows() const noexcept { return room_->sel.size(); }
    void clear() noexcept { give_sort_room(std::move(room_)); }
    // The result's rows from `from`, `n` of them, to `out` at `at`.
    void copy(size_t from, size_t n, Frame out, size_t at) const noexcept;

private:
    struct Part {        // a column in a key: (cell - min) << shift
        size_t column;
        Word min;
        unsigned shift;
    };
    struct Key {         // some neighbouring columns, whose values' ranges fit in a word
        std::vector<Part> parts;
        unsigned bits{};
    };
    using Wide = detail::SortRoom::Wide;

    void load(std::span<const BatchView> in, size_t n);
    void plan();
    void pack(const Key& key);
    template <typename T> void order(std::vector<T>& a, std::vector<T>& tmp, unsigned low, unsigned bits);
    bool same(uint32_t a, uint32_t b) const noexcept;
    template <typename Same> void consolidate(Same&& same);

    size_t k_;
    size_t n_{};
    std::vector<const Word*> cols_;
    const int64_t* weights_{};
    std::vector<Key> keys_;
    std::vector<size_t> varying_;         // the columns of more than one value
    std::unique_ptr<detail::SortRoom> room_;
};

// Two sorted batches as one, a part at a time.
class Merger {
public:
    void start(BatchView a, BatchView b) noexcept;
    // At most `room` more rows, to `out` at `at`; fewer only at the end.
    size_t next(size_t room, Frame out, size_t at);

private:
    // Rows chosen and copied at a time: what it works in stays in the cache.
    static constexpr size_t PART = 4096;
    size_t part(size_t room, Frame out, size_t at, uint32_t* sel);

    BatchView in_[2];
    size_t at_[2]{};
};

// All its rows into a frame that has room for them.
inline void fill(Frame to, BatchView from) noexcept
{
    for (size_t c = 0; c < from.columns(); c++) {
        std::copy_n(from.column(c), from.rows(), to.column(c));
    }
    std::copy_n(from.weights(), from.rows(), to.weights());
    to.set_rows(from.rows());
}
// Its rows in a batch with room for no more.
Expected<Batch> copy_of(BatchView from);

std::unique_ptr<Node> make_sort(size_t columns);
std::unique_ptr<Node> make_merge(size_t columns);
std::unique_ptr<Node> make_join(size_t left, size_t right, size_t key, std::vector<uint32_t> out);
std::unique_ptr<Node> make_distinct(size_t columns);
std::unique_ptr<Node> make_extreme(size_t columns, size_t key, bool last);
std::unique_ptr<Node> make_select(size_t columns, std::vector<Word> consts, std::vector<SelectOp> code,
                                  std::optional<uint32_t> keep, std::vector<uint32_t> out);

}
