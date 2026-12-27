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

// Up to so many rows a table most of whose rows cancel one another is merged whole at once. Above it their
// time comes with the merges of the levels: no step waits for a large table.
constexpr size_t TIDY = 1 << 16;

// The runs' numbers, the process's.
constinit std::atomic<uint64_t> last_number{0};

// The least level whose runs are of this size: level 0 has those of a young frame at most,
// and each next one twice as many.
size_t level_of(size_t rows) noexcept { return size_t(std::bit_width((rows - 1) / Arrangement::YOUNG)); }

static_assert(Arrangement::YOUNG == FRAME_ROWS);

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
    Batch young;                      // none while it has no rows, and grows with them
    std::vector<Run> runs;            // the base's first
    std::span<const Run> below;
    int64_t sum{};                    // of the weights: no fewer than the rows that are there, where none is below 0
    size_t total{};                   // the runs' rows, without the base's
    size_t fuel{};                    // for `tidy`, in rows merged: the rows that came pay for it

    ~Impl() { give_frame(std::move(young)); }

    size_t newest() const noexcept { return young ? young.rows() : 0; }

    // The young rows in a frame for `rows`.
    Expected<void> refit(size_t rows)
    {
        LOGOS_TRY(auto to, take_frame(columns, rows));
        fill(to.frame(), young.view());
        give_frame(std::exchange(young, std::move(to)));
        return {};
    }

    Expected<void> add(BatchView change, bool last)
    {
        const size_t n = change.rows();
        if (n == 0) {
            return {};
        }
        sum += weight_of(change);
        fuel += FUEL * n;
        if (n > YOUNG) {
            LOGOS_TRY(auto b, copy_of(change));
            LOGOS_TRY_VOID(put(std::move(b)));
            LOGOS_TRY_VOID(work(n));
        }
        else {
            if (newest() + n > YOUNG) {
                LOGOS_TRY(auto b, copy_of(young.view()));
                give_frame(std::exchange(young, {}));
                LOGOS_TRY_VOID(put(std::move(b)));
                LOGOS_TRY_VOID(work(YOUNG));
            }
            const size_t had = newest();
            if (young && n <= 1 + had / 8) {
                if (had + n > young.frame().capacity()) {
                    LOGOS_TRY_VOID(refit(had + n));
                }
                insert(change);
            }
            else {
                LOGOS_TRY(auto to, take_frame(columns, had + n));
                if (had) {
                    Merger merger;
                    merger.start(young.view(), change);
                    to.frame().set_rows(merger.next(YOUNG, to.frame(), 0));
                }
                else {
                    fill(to.frame(), change);
                }
                give_frame(std::exchange(young, std::move(to)));
            }
            // What went leaves no room behind it.
            if (young.rows() == 0) {
                give_frame(std::exchange(young, {}));
            }
            else if (young.rows() * 8 <= young.frame().capacity() && young.frame().capacity() > FRAME_LEAST) {
                LOGOS_TRY_VOID(refit(young.rows()));
            }
        }
        list();
        return last && !levels.empty() ? tidy() : Expected<void>{};
    }

    static int64_t weight_of(BatchView b) noexcept
    {
        Word w = 0;
        for (size_t i = 0; i < b.rows(); i++) {
            w += Word(b.weights()[i]);
        }
        return int64_t(w);
    }

    // One run of all, once most rows only take others back: a table that nothing comes to any more would keep
    // them, and the merges that wait.
    Expected<void> tidy()
    {
        if (total > TIDY || total > fuel || total <= 2 * size_t(std::max<int64_t>(sum, 0))) {
            return {};
        }
        fuel -= total;
        std::vector<BatchView> all;
        for (const auto& r: std::span(runs).subspan(below.size())) {
            all.push_back(r.rows);
        }
        LOGOS_TRY(auto one, sorted(all, columns));
        levels.clear();
        give_frame(std::exchange(young, {}));
        if (one.rows() > YOUNG) {
            LOGOS_TRY_VOID(put(std::move(one)));
        }
        else if (one.rows()) {
            LOGOS_TRY(young, take_frame(columns, one.rows()));
            fill(young.frame(), one.view());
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
        const size_t n = level.merger.next(room, out, level.done);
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
        runs.assign(below.begin(), below.end());
        total = newest();
        for (size_t l = levels.size(); l-- > 0;) {
            for (const auto& r: levels[l].runs) {
                runs.push_back(Run{r.number, r.rows.view()});
                total += r.rows.rows();
            }
        }
        if (newest()) {
            runs.push_back(Run{0, young.view()});
        }
    }
};

Arrangement::Arrangement(size_t columns) noexcept: columns_(columns) {}
Arrangement::Arrangement(Arrangement&&) noexcept = default;
Arrangement& Arrangement::operator=(Arrangement&&) noexcept = default;
Arrangement::~Arrangement() noexcept = default;

Expected<Arrangement> Arrangement::make(size_t columns) { return Arrangement(columns); }

Arrangement Arrangement::on(const Arrangement& base) noexcept
{
    Arrangement a(base.columns_);
    a.base_ = base.runs().empty() ? nullptr : &base;
    return a;
}

Arrangement::Impl& Arrangement::impl()
{
    if (!impl_) {
        impl_ = std::make_unique<Impl>();
        impl_->columns = columns_;
        if (base_) {
            impl_->below = base_->runs();
        }
    }
    return *impl_;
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
        if (r.number) {
            a.impl().sum += Impl::weight_of(r.rows.view());
            LOGOS_TRY_VOID(a.impl().put(std::move(r)));
        }
        else {
            LOGOS_TRY_VOID(a.impl().add(r.rows.view(), false));
        }
    }
    if (a.impl_) {
        a.impl_->list();
    }
    return a;
}

Expected<void> Arrangement::add(BatchView change, bool last)
{
    if (change.columns() != columns_) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "an arrangement of {} columns: a change of {}", columns_, change.columns());
    }
    return change.rows() ? impl().add(change, last) : Expected<void>{};
}

void Arrangement::clear_own() noexcept { impl_.reset(); }

Expected<void> Arrangement::replace_own(Arrangement&& rows)
{
    if (rows.columns_ != columns_ || rows.base_) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "an arrangement of {} columns gets the rows of one of {}{}", columns_, rows.columns_,
                          rows.base_ ? " that stands on another" : "");
    }
    impl_ = std::move(rows.impl_);
    if (impl_ && base_) {
        impl_->below = base_->runs();
        impl_->list();
    }
    return {};
}

Expected<void> Arrangement::settle()
{
    if (own().empty() || (own().size() == 1 && own()[0].number)) {
        return {};
    }
    std::vector<BatchView> all;
    for (const Run& r: own()) {
        all.push_back(r.rows);
    }
    LOGOS_TRY(auto one, sorted(all, columns_));
    impl_.reset();
    if (one.rows()) {
        impl().sum = Impl::weight_of(one.view());
        LOGOS_TRY_VOID(impl().put(std::move(one)));
        impl().list();
    }
    return {};
}

std::span<const Arrangement::Run> Arrangement::runs() const noexcept
{
    if (impl_) [[likely]] {
        return impl_->runs;
    }
    return base_ ? base_->runs() : std::span<const Run>{};
}
std::span<const Arrangement::Run> Arrangement::own() const noexcept
{
    return impl_ ? std::span<const Run>(impl_->runs).subspan(impl_->below.size()) : std::span<const Run>{};
}

size_t Arrangement::bytes() const noexcept
{
    if (!impl_) {
        return 0;
    }
    const auto of = [](const Batch& b) { return b ? b.image().size() : 0; };
    size_t n = of(impl_->young);
    for (const auto& l: impl_->levels) {
        n += of(l.out);
        for (const auto& r: l.runs) {
            n += of(r.rows);
        }
    }
    return n;
}

size_t Arrangement::rows() const noexcept { return (impl_ ? impl_->total : 0) + (base_ ? base_->rows() : 0); }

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
