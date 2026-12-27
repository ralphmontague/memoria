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

// A relation or a memory kept sorted (docs/flow-design.md, 6): immutable runs that merge by
// their sizes, a part of the work at a time, and the newest rows in one small frame.

#pragma once

#include <memoria/flow/batch.hpp>

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace memoria::flow {

class Arrangement {
public:
    // The rows of the newest changes, kept in place until there are so many, in a frame of their size; none, and it has no frame.
    static constexpr size_t YOUNG = 1024;

    // A sorted batch of it. A run of one number never changes, so that a device or a store may
    // keep a copy, and no other of this process has its number; 0 is the frame of the newest
    // rows, which does change.
    struct Run {
        uint64_t number;
        BatchView rows;
    };

    static Expected<Arrangement> make(size_t columns);
    // One put together again from what `runs` gave, the numbers with it: `number` given to each, and
    // to none that is made after.
    struct Sealed {
        uint64_t number;
        Batch rows;
    };
    static Expected<Arrangement> of(size_t columns, std::vector<Sealed> runs);
    // One with the rows of another, which it never changes nor merges with its own: `base` outlives it, is not changed meanwhile, and
    // stands on none itself. A row of the base's that goes is one of weight -1 here.
    static Arrangement on(const Arrangement& base) noexcept;
    Arrangement(Arrangement&&) noexcept;
    Arrangement& operator=(Arrangement&&) noexcept;
    ~Arrangement() noexcept;

    // Adds a sorted batch's weights to the rows'. What `runs` gave is no longer valid. `last`: no other batch of
    // the same change follows, so that rows which cancel one another may be merged away.
    Expected<void> add(BatchView change, bool last = true);

    // Another's rows, one that stands on none, in place of its own, with the runs' numbers. Without one it has none of its own.
    Expected<void> replace_own(Arrangement&& rows);
    void clear_own() noexcept;

    // All its own rows in one run, or none: for one that others are to stand on.
    Expected<void> settle();

    // A row's weight is the sum of its weights in the runs; it may be 0. The base's runs are the first.
    std::span<const Run> runs() const noexcept;
    // Those that are not the base's.
    std::span<const Run> own() const noexcept;
    // The runs' rows together: those of the relation, and those not yet merged away.
    size_t rows() const noexcept;
    size_t columns() const noexcept { return columns_; }
    // Of the batches it holds itself, the merges' that are not done with them.
    size_t bytes() const noexcept;

    // The runs' rows whose first `key` columns are those of row `i` of `like`, and whether some
    // run has more than `limit` of them: by two searches a run, by one.
    size_t count(BatchView like, size_t i, size_t key) const noexcept;
    bool more(BatchView like, size_t i, size_t key, size_t limit) const noexcept;

private:
    struct Impl;
    explicit Arrangement(size_t columns) noexcept;
    size_t columns_;
    const Arrangement* base_{};
    std::unique_ptr<Impl> impl_;            // made with the first rows
    Impl& impl();
};

}
