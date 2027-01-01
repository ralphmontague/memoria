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

#include "places.hpp"

#include <algorithm>
#include <array>
#include <queue>

namespace memoria::sql {

namespace {

// The pairs of a spill from a word on.
class PairsOf {
public:
    static Expected<PairsOf> from(SpillCtr& c, uint64_t word)
    {
        PairsOf r;
        LOGOS_TRY(r.cur_, c.read_from(word));
        return r;
    }

    Expected<bool> next(Places::At& x)
    {
        LOGOS_TRY(const bool first, word(x.first));
        if (!first) return false;
        LOGOS_TRY(const bool second, word(x.second));
        if (!second) return make_error(ErrorCode::CORRUPT_DATA, "a spilled index ends within a pair");
        return true;
    }

private:
    std::unique_ptr<SpillCtr::Cursor> cur_;
    std::span<const uint64_t> piece_;

    Expected<bool> word(uint64_t& w)
    {
        while (piece_.empty()) {
            LOGOS_TRY(const bool more, cur_->next(piece_));
            if (!more) return false;
        }
        w = piece_.front();
        piece_ = piece_.subspan(1);
        return true;
    }
};

// Pairs on their way to a spill.
class PairsTo {
public:
    explicit PairsTo(SpillCtr& to): to_(to) {}

    Expected<void> add(const Places::At& x)
    {
        words_[n_++] = x.first;
        words_[n_++] = x.second;
        return n_ == words_.size() ? flush() : Expected<void>{};
    }
    Expected<void> flush()
    {
        if (n_) { LOGOS_TRY_VOID(to_.append(std::span(words_).first(n_))); }
        n_ = 0;
        return {};
    }

private:
    SpillCtr& to_;
    std::vector<uint64_t> words_ = std::vector<uint64_t>(8192);
    size_t n_{};
};

}

size_t Places::most(const Ctx& ctx) noexcept { return ctx.work_mem > 0 && ctx.st ? std::max<size_t>(size_t(ctx.work_mem) / sizeof(At), 1) : SIZE_MAX; }

void Places::expect(uint64_t rows, const Ctx& ctx) { at_.reserve(size_t(std::min<uint64_t>(rows, most(ctx)))); }

Expected<void> Places::add(uint64_t hash, uint64_t place, Ctx& ctx)
{
    if (at_.size() >= most(ctx)) { LOGOS_TRY_VOID(run(ctx)); }
    at_.emplace_back(hash, place);
    return {};
}

// What is in memory becomes a run.
Expected<void> Places::run(Ctx& ctx)
{
    std::ranges::sort(at_);
    LOGOS_TRY(auto to, ctx.st->create_spill());
    PairsTo w(*to);
    for (const At& x: at_) { LOGOS_TRY_VOID(w.add(x)); }
    LOGOS_TRY_VOID(w.flush());
    runs_.push_back(std::move(to));
    at_.clear();
    return {};
}

Expected<void> Places::made(Ctx& ctx)
{
    if (runs_.empty()) {
        std::ranges::sort(at_);
        return {};
    }
    LOGOS_TRY_VOID(run(ctx));
    at_ = {};
    LOGOS_TRY(all_, ctx.st->create_spill());
    PairsTo w(*all_);
    std::vector<PairsOf> from;
    using Next = std::pair<At, size_t>;
    std::priority_queue<Next, std::vector<Next>, std::greater<>> next;
    for (size_t i = 0; i < runs_.size(); i++) {
        LOGOS_TRY(from.emplace_back(), PairsOf::from(*runs_[i], 0));
        At x;
        LOGOS_TRY(const bool is, from[i].next(x));
        if (is) next.emplace(x, i);
    }
    while (!next.empty()) {
        if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
        auto [x, i] = next.top();
        next.pop();
        if (size_++ % Step == 0) steps_.push_back(x.first);
        LOGOS_TRY_VOID(w.add(x));
        LOGOS_TRY(const bool is, from[i].next(x));
        if (is) next.emplace(x, i);
    }
    LOGOS_TRY_VOID(w.flush());
    from.clear();
    runs_.clear();
    return {};
}

Expected<void> Places::find(uint64_t hash, std::vector<uint64_t>& out)
{
    if (!all_) {
        for (const At& x: std::ranges::equal_range(at_, hash, {}, &At::first)) out.push_back(x.second);
        return {};
    }
    // The first of the hash may stand before the first step that has it.
    const size_t step = size_t(std::ranges::lower_bound(steps_, hash) - steps_.begin());
    LOGOS_TRY(auto pairs, PairsOf::from(*all_, uint64_t(step ? step - 1 : 0) * Step * 2));
    for (At x;;) {
        LOGOS_TRY(const bool is, pairs.next(x));
        if (!is || x.first > hash) return {};
        if (x.first == hash) out.push_back(x.second);
    }
}

}
