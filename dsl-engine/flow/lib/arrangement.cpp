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

#include <memoria/flow/arrangement.hpp>

#include "operators.hpp"
#include "rows.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>

namespace memoria::flow {

namespace {

// The rows merged at each level for a row added. Two runs of a level are under 4 times the
// rows that must come before the level gets another, so its merge is done by then.
constexpr size_t FUEL = 4;

// The runs' numbers, the process's.
constinit std::atomic<uint64_t> last_number{0};

// The least level whose runs are of this size: level 0 has those of a young frame at most,
// and each next one twice as many.
size_t level_of(size_t rows) noexcept { return size_t(std::bit_width((rows - 1) / Arrangement::YOUNG)); }

Expected<Batch> copy_of(BatchView from)
{
    LOGOS_TRY(auto b, Batch::make(from.columns(), from.rows(), Batch::Fill::raw));
    const Frame to = b.frame();
    for (size_t c = 0; c < from.columns(); c++) {
        std::copy_n(from.column(c), from.rows(), to.column(c));
    }
    std::copy_n(from.weights(), from.rows(), to.weights());
    to.set_rows(from.rows());
    return b;
}

}

struct Arrangement::Impl {
    struct Level {
        std::vector<Sealed> runs;     // two are being merged
        Merger merger;
        Batch out;
        size_t done{};
    };

    size_t columns{};
    std::vector<Level> levels;
    Batch young, spare;
    Merger merger;
    std::vector<Run> runs;

    Expected<void> add(BatchView change)
    {
        const size_t n = change.rows();
        if (n == 0) {
            return {};
        }
        if (n > YOUNG) {
            LOGOS_TRY(auto b, copy_of(change));
            LOGOS_TRY_VOID(put(std::move(b)));
            LOGOS_TRY_VOID(work(n));
        }
        else {
            if (young.rows() + n > YOUNG) {
                LOGOS_TRY(auto b, copy_of(young.view()));
                young.frame().set_rows(0);
                LOGOS_TRY_VOID(put(std::move(b)));
                LOGOS_TRY_VOID(work(YOUNG));
            }
            if (n <= 1 + young.rows() / 8) {
                insert(change);
            }
            else {
                merger.start(young.view(), change);
                const size_t m = merger.next(YOUNG);
                merger.copy(spare.frame(), 0);
                spare.frame().set_rows(m);
                std::swap(young, spare);
            }
        }
        list();
        return {};
    }

    // A few rows into the young frame, each at its place.
    void insert(BatchView change) noexcept
    {
        const Frame f = young.frame();
        size_t at = 0;
        for (size_t i = 0; i < change.rows(); i++) {
            at = seek(f.view(), at, change, i, columns, false);
            const size_t n = f.rows();
            const int64_t w = change.weights()[i];
            auto shift = [&](size_t to, size_t from) {
                for (size_t c = 0; c < columns; c++) {
                    std::memmove(f.column(c) + to, f.column(c) + from, (n - from) * 8);
                }
                std::memmove(f.weights() + to, f.weights() + from, (n - from) * 8);
                f.set_rows(n + to - from);
            };
            if (at < n && compare(f.view(), at, change, i, columns) == 0) {
                const int64_t sum = int64_t(Word(f.weights()[at]) + Word(w));
                if (sum == 0) {
                    shift(at, at + 1);
                }
                else {
                    f.weights()[at] = sum;
                }
                continue;
            }
            shift(at + 1, at);
            for (size_t c = 0; c < columns; c++) {
                f.column(c)[at] = change.column(c)[i];
            }
            f.weights()[at] = w;
        }
    }

    // A run into its level. A level that has two is still merging them: that is finished first.
    Expected<void> put(Batch run) { return put(Sealed{last_number.fetch_add(1, std::memory_order_relaxed) + 1, std::move(run)}); }
    Expected<void> put(Sealed sealed)
    {
        const Batch& run = sealed.rows;
        if (run.rows() == 0) {
            return {};
        }
        const size_t l = level_of(run.rows());
        if (levels.size() <= l) {
            levels.resize(l + 1);
        }
        while (levels[l].runs.size() == 2) {
            LOGOS_TRY_VOID(merge(l, SIZE_MAX));
        }
        Level& level = levels[l];
        level.runs.push_back(std::move(sealed));
        if (level.runs.size() == 2) {
            const BatchView a = level.runs[0].rows.view(), b = level.runs[1].rows.view();
            LOGOS_TRY(level.out, Batch::make(columns, a.rows() + b.rows(), Batch::Fill::raw));
            level.merger.start(a, b);
            level.done = 0;
        }
        return {};
    }

    // At most `rows` more rows of the level's merge; the result to its level at the end.
    Expected<void> merge(size_t l, size_t rows)
    {
        Level& level = levels[l];
        const Frame out = level.out.frame();
        const size_t room = std::min(rows, out.capacity() - level.done);
        const size_t n = level.merger.next(room);
        level.merger.copy(out, level.done);
        level.done += n;
        if (n == room && level.done < out.capacity()) {
            return {};
        }
        Batch b = std::move(level.out);
        level.runs.clear();
        const size_t slack = out.capacity() - level.done;
        out.set_rows(level.done);
        if (slack > out.capacity() / 4) {        // many rows cancelled: their memory back
            LOGOS_TRY(b, copy_of(out.view()));
        }
        else if (slack) {
            for (size_t c = 0; c < columns; c++) {
                std::memset(out.column(c) + level.done, 0, slack * 8);
            }
            std::memset(out.weights() + level.done, 0, slack * 8);
        }
        return put(std::move(b));
    }

    // The merges' share of the work for `rows` rows added.
    Expected<void> work(size_t rows)
    {
        for (size_t l = 0; l < levels.size(); l++) {
            if (levels[l].runs.size() == 2) {
                LOGOS_TRY_VOID(merge(l, FUEL * rows));
            }
        }
        return {};
    }

    void list()
    {
        runs.clear();
        for (size_t l = levels.size(); l-- > 0;) {
            for (const auto& r: levels[l].runs) {
                runs.push_back(Run{r.number, r.rows.view()});
            }
        }
        if (young.rows()) {
            runs.push_back(Run{0, young.view()});
        }
    }
};

Arrangement::Arrangement(std::unique_ptr<Impl> impl) noexcept: impl_(std::move(impl)) {}
Arrangement::Arrangement(Arrangement&&) noexcept = default;
Arrangement& Arrangement::operator=(Arrangement&&) noexcept = default;
Arrangement::~Arrangement() noexcept = default;

Expected<Arrangement> Arrangement::make(size_t columns)
{
    auto impl = std::make_unique<Impl>();
    impl->columns = columns;
    LOGOS_TRY(impl->young, Batch::make(columns, YOUNG));
    LOGOS_TRY(impl->spare, Batch::make(columns, YOUNG));
    return Arrangement(std::move(impl));
}

Expected<Arrangement> Arrangement::of(size_t columns, std::vector<Sealed> runs)
{
    LOGOS_TRY(auto a, make(columns));
    uint64_t last = 0;
    for (auto& r: runs) {
        last = std::max(last, r.number);
    }
    for (uint64_t now = last_number; now < last && !last_number.compare_exchange_weak(now, last);) {
    }
    for (auto& r: runs) {
        if (r.rows.columns() != columns) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "an arrangement of {} columns: a run of {}", columns, r.rows.columns());
        }
        LOGOS_TRY_VOID(r.number ? a.impl_->put(std::move(r)) : a.impl_->add(r.rows.view()));
    }
    a.impl_->list();
    return a;
}

Expected<void> Arrangement::add(BatchView change)
{
    if (change.columns() != impl_->columns) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "an arrangement of {} columns: a change of {}", impl_->columns,
                          change.columns());
    }
    return impl_->add(change);
}

std::span<const Arrangement::Run> Arrangement::runs() const noexcept { return impl_->runs; }
size_t Arrangement::columns() const noexcept { return impl_->columns; }

size_t Arrangement::rows() const noexcept
{
    size_t n = 0;
    for (const auto& r: impl_->runs) {
        n += r.rows.rows();
    }
    return n;
}

size_t Arrangement::count(BatchView like, size_t i, size_t key) const noexcept
{
    size_t n = 0;
    for (const Run& r: runs()) {
        const size_t from = seek(r.rows, 0, like, i, key, false, r.rows.rows() / 2);
        n += seek(r.rows, from, like, i, key, true) - from;
    }
    return n;
}

bool Arrangement::more(BatchView like, size_t i, size_t key, size_t limit) const noexcept
{
    return std::ranges::any_of(runs(), [&](const Run& r) {
        if (r.rows.rows() <= limit) {
            return false;
        }
        const size_t at = seek(r.rows, 0, like, i, key, false, r.rows.rows() / 2) + limit;
        return at < r.rows.rows() && compare(r.rows, at, like, i, key) == 0;
    });
}

}
