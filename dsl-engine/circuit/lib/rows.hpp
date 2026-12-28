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

// Rows between the circuit's operators, and the flow's nodes run on them.

#pragma once

#include <memoria/flow/arrangement.hpp>
#include <memoria/flow/node.hpp>
#include <memoria/flow/spare.hpp>

#include <algorithm>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace memoria::circuit {

using flow::BatchView;
using flow::Word;

// Rows of some columns in frames that the thread lends (memoria/flow/spare.hpp). They are the owner's own
// memory: it may go on in another thread. Rows that stay after a step are to `fit`.
class Rows {
public:
    explicit Rows(size_t columns): columns_(columns) {}
    Rows(Rows&& o) noexcept: columns_(o.columns_), frames_(std::move(o.frames_)) { o.frames_.clear(); }
    Rows& operator=(Rows&& o) noexcept
    {
        std::swap(columns_, o.columns_);
        std::swap(frames_, o.frames_);
        return *this;
    }
    ~Rows() noexcept { clear(); }

    void clear() noexcept
    {
        for (auto& f: frames_) {
            flow::give_frame(std::move(f));
        }
        frames_.clear();
    }

    // In frames of their size, and not of what an operator might have put out.
    Expected<void> fit()
    {
        const auto loose = [](flow::Batch& f) { return f.frame().capacity() > flow::frame_size(f.rows()); };
        if (std::ranges::none_of(frames_, loose)) {
            return {};
        }
        Rows tight(columns_);
        for (const auto& f: frames_) {
            LOGOS_TRY_VOID(tight.append(f.view(), 0, f.rows()));
        }
        *this = std::move(tight);
        return {};
    }

    size_t columns() const noexcept { return columns_; }
    bool empty() const noexcept { return frames_.empty(); }
    size_t size() const noexcept
    {
        size_t n = 0;
        for (const auto& f: frames_) {
            n += f.rows();
        }
        return n;
    }
    std::span<const flow::Batch> frames() const noexcept { return frames_; }

    void push(flow::Batch frame) { frames_.push_back(std::move(frame)); }
    void negate() noexcept
    {
        for (auto& f: frames_) {
            int64_t* const w = f.frame().weights();
            for (size_t i = 0; i < f.rows(); i++) {
                w[i] = -w[i];
            }
        }
    }
    // Every weight 1.
    void once() noexcept
    {
        for (auto& f: frames_) {
            std::fill_n(f.frame().weights(), f.rows(), 1);
        }
    }
    // The other's rows too. An operator puts out a whole frame, whatever is in it: a few rows go to where there is room, for a recursion takes
    // some of them at each level, and 24 KB a level made 5 GB of 200,000.
    void take(Rows&& o)
    {
        for (auto& f: o.frames_) {
            const size_t n = f.rows(), have = frames_.empty() ? 0 : frames_.back().rows();
            if (have && n <= f.frame().capacity() / 4 && have + n <= frames_.back().frame().capacity()) {
                const flow::Frame to = frames_.back().frame();
                for (size_t c = 0; c < columns_; c++) {
                    std::copy_n(f.view().column(c), n, to.column(c) + have);
                }
                std::copy_n(f.view().weights(), n, to.weights() + have);
                to.set_rows(have + n);
                flow::give_frame(std::move(f));
            }
            else {
                frames_.push_back(std::move(f));
            }
        }
        o.frames_.clear();
    }
    Expected<void> append(std::span<const Word> row, int64_t weight)
    {
        LOGOS_TRY(const flow::Frame f, room(1));
        const size_t n = f.rows();
        for (size_t c = 0; c < columns_; c++) {
            f.column(c)[n] = row[c];
        }
        f.weights()[n] = weight;
        f.set_rows(n + 1);
        return {};
    }
    // Rows [from, to) of a batch of as many columns.
    Expected<void> append(BatchView b, size_t from, size_t to)
    {
        while (from < to) {
            LOGOS_TRY(const flow::Frame f, room(to - from));
            const size_t at = f.rows(), n = std::min(to - from, f.capacity() - at);
            for (size_t c = 0; c < columns_; c++) {
                std::copy_n(b.column(c) + from, n, f.column(c) + at);
            }
            std::copy_n(b.weights() + from, n, f.weights() + at);
            f.set_rows(at + n);
            from += n;
        }
        return {};
    }

private:
    // The last frame with room for some of `more` rows: it grows with them up to a whole one.
    Expected<flow::Frame> room(size_t more)
    {
        const size_t have = frames_.empty() ? 0 : frames_.back().rows();
        if (have && have + more <= frames_.back().frame().capacity()) [[likely]] {
            return frames_.back().frame();
        }
        if (frames_.empty() || have == flow::FRAME_ROWS) {
            LOGOS_TRY(auto f, flow::take_frame(columns_, std::min(more, flow::FRAME_ROWS)));
            frames_.push_back(std::move(f));
        }
        else if (const size_t want = std::min(have + more, flow::FRAME_ROWS); want > frames_.back().frame().capacity()) {
            LOGOS_TRY(auto f, flow::take_frame(columns_, want));
            const flow::Frame to = f.frame(), from = frames_.back().frame();
            for (size_t c = 0; c < columns_; c++) {
                std::copy_n(from.column(c), have, to.column(c));
            }
            std::copy_n(from.weights(), have, to.weights());
            to.set_rows(have);
            flow::give_frame(std::exchange(frames_.back(), std::move(f)));
        }
        return frames_.back().frame();
    }

    size_t columns_;
    std::vector<flow::Batch> frames_;
};

// A node made at its first use, from its description.
using NodePtr = std::unique_ptr<flow::Node>;

// Runs nodes; counts the rows they put out.
class Runner {
public:
    uint64_t rows{};
    uint64_t most = std::numeric_limits<uint64_t>::max();       // more are REFUSED
    // Asked now and then whether to go on, with the rows since the last time; its error is the step's.
    static constexpr uint64_t OFTEN = 1 << 16;
    std::function<Expected<void>(size_t rows)> poll;
    uint64_t polled{};
    // `poll` has told an error where a step cannot end: it is asked again soon. While a step is taken back none is heard.
    bool stopped{};
    bool deaf{};

    // The nodes that do for any rows, by their columns.
    struct Common {
        std::vector<NodePtr> sorts, distincts;
    };
    Common own;
    Common* lent{};             // in place of its own, while there are some

    void begin() noexcept
    {
        rows = polled = 0;
        stopped = false;
    }

    // A table took rows: when they are enough, whoever waits for the thread has a turn, and the step goes on.
    static constexpr uint64_t TURN = 1 << 14;
    uint64_t taken{};
    void took(size_t n)
    {
        if ((taken += n) >= TURN) [[unlikely]] {
            taken = 0;
            breathe();
        }
    }
    [[gnu::noinline]] void breathe()
    {
        if (poll && !stopped && !poll(0) && !deaf) {
            stopped = true;
            polled = rows - OFTEN;
        }
    }
    // While a step is taken back: what ended it does not end that.
    struct Deaf {
        Runner& run;
        explicit Deaf(Runner& run) noexcept: run(run)
        {
            run.deaf = true;
            run.stopped = false;
        }
        Deaf(const Deaf&) = delete;
        ~Deaf() { run.deaf = false; }
    };
    // Whether the step was to end; it does at the latest here.
    Expected<void> told()
    {
        return !stopped ? Expected<void>{} : poll(0);
    }

    // Rows that were put out: whether to go on.
    Expected<void> count(size_t n)
    {
        rows += n;
        if (rows > most) [[unlikely]] {
            return make_error(ErrorCode::REFUSED, "a step's work went over {} rows", most);
        }
        if (rows - polled >= OFTEN && poll) [[unlikely]] {
            auto go = poll(size_t(rows - std::exchange(polled, rows)));
            return deaf ? Expected<void>{} : std::move(go);
        }
        return {};
    }

    // The rows sorted by all their columns, equal ones one: frames that follow one another.
    Expected<Rows> sort(Rows in)
    {
        if (in.empty()) {
            return in;
        }
        if (in.frames().size() == 1 && in.frames()[0].rows() == 1 && in.frames()[0].view().weights()[0] != 0) {
            LOGOS_TRY_VOID(count(1));       // one row is in order
            return in;
        }
        NodePtr& n = at(common().sorts, in.columns());
        if (!n) {
            LOGOS_TRY_VOID(describe(n, flow::describe_sort(in.columns())));
        }
        LOGOS_TRY_VOID(push(*n, 0, in));
        return drive(*n);
    }

    // `left`, sorted, with all the runs of `right`.
    Expected<Rows> join(NodePtr& n, const Rows& left, const flow::Arrangement& right, size_t key,
                        std::span<const uint32_t> out)
    {
        if (left.empty() || right.runs().empty()) {
            return Rows(out.size());
        }
        if (!n) {
            LOGOS_TRY_VOID(describe(n, flow::describe_join(left.columns(), right.columns(), key, out)));
        }
        LOGOS_TRY_VOID(push(*n, 0, left));
        LOGOS_TRY_VOID(push(*n, 1, right));
        return drive(*n);
    }

    // The changes, sorted, as those of a set.
    Expected<Rows> distinct(const Rows& change, const flow::Arrangement& counts)
    {
        const size_t columns = change.columns();
        NodePtr& n = at(common().distincts, columns);
        if (!n) {
            LOGOS_TRY_VOID(describe(n, flow::describe_distinct(columns)));
        }
        Rows out(columns);
        for (const auto& f: change.frames()) {
            LOGOS_TRY_VOID(clean(*n, n->push(0, f.view())));
            LOGOS_TRY_VOID(push(*n, 1, counts));
            LOGOS_TRY(auto r, drive(*n));
            out.take(std::move(r));
        }
        return out;
    }

    // Each group's first or last row.
    Expected<Rows> extreme(NodePtr& n, const Rows& groups, const flow::Arrangement& rows, size_t key, bool last)
    {
        if (!n) {
            LOGOS_TRY_VOID(describe(n, flow::describe_extreme(rows.columns(), key, last)));
        }
        LOGOS_TRY_VOID(push(*n, 0, groups));
        LOGOS_TRY_VOID(push(*n, 1, rows));
        return drive(*n);
    }

    Expected<Rows> select(NodePtr& n, const Rows& in)
    {
        LOGOS_TRY_VOID(push(*n, 0, in));
        return drive(*n);
    }

    static Expected<void> describe(NodePtr& n, Expected<flow::lw::WritCtr> d)
    {
        LOGOS_TRY(auto doc, std::move(d));
        LOGOS_TRY(n, flow::make_node({doc.blob_data(), doc.blob_size()}));
        return {};
    }

    // By a number, made empty if it was not there.
    static NodePtr& at(std::vector<NodePtr>& nodes, size_t i)
    {
        if (nodes.size() <= i) [[unlikely]] {
            nodes.resize(i + 1);
        }
        return nodes[i];
    }

private:
    Common& common() noexcept { return lent ? *lent : own; }

    // After an error nothing is left in the node: another may have it next.
    static Expected<void> clean(flow::Node& n, Expected<void> st)
    {
        if (!st) [[unlikely]] {
            n.reset();
        }
        return st;
    }
    static Expected<void> push(flow::Node& n, size_t port, const Rows& in)
    {
        for (const auto& f: in.frames()) {
            LOGOS_TRY_VOID(clean(n, n.push(port, f.view())));
        }
        return {};
    }
    static Expected<void> push(flow::Node& n, size_t port, const flow::Arrangement& in)
    {
        for (const auto& run: in.runs()) {
            LOGOS_TRY_VOID(clean(n, n.push(port, run.rows)));
        }
        return {};
    }

    Expected<Rows> drive(flow::Node& n)
    {
        for (size_t p = 0; p < n.ports(); p++) {
            LOGOS_TRY_VOID(clean(n, n.finish(p)));
        }
        Rows out(n.columns_out());
        for (bool more = true; more;) {
            auto frame = flow::take_frame(n.columns_out());
            if (!frame) [[unlikely]] {
                n.reset();
                return std::unexpected(std::move(frame.error()));
            }
            flow::Batch f = std::move(*frame);
            auto r = n.pull(f.frame());
            const size_t got = r ? f.rows() : 0;
            if (got) {
                out.push(std::move(f));
                if (auto go = count(got); !go) [[unlikely]] {
                    n.reset();
                    return std::unexpected(std::move(go.error()));
                }
            }
            else {
                flow::give_frame(std::move(f));
            }
            if (!r) {
                n.reset();
                return std::unexpected(std::move(r.error()));
            }
            more = *r;
        }
        n.reset();
        return out;
    }
};

}
