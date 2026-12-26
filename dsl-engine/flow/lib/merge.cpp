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

#include "operators.hpp"
#include "rows.hpp"

#include <algorithm>

namespace memoria::flow {

void Merger::start(BatchView a, BatchView b) noexcept
{
    in_[0] = a;
    in_[1] = b;
    at_[0] = at_[1] = 0;
}

size_t Merger::next(size_t room, Frame out, size_t at)
{
    room = std::min(room, in_[0].rows() - at_[0] + in_[1].rows() - at_[1]);
    const Room sel((std::min(room, PART) + 1) / 2);         // row << 1 | which batch
    size_t done = 0;
    while (done < room) {
        const size_t want = std::min(room - done, PART), n = part(want, out, at + done, sel.as<uint32_t>());
        done += n;
        if (n < want) {
            break;
        }
    }
    return done;
}

size_t Merger::part(size_t room, Frame out, size_t at, uint32_t* sel)
{
    const auto [a, b] = in_;
    auto [i, j] = at_;
    int64_t* const weights = out.weights() + at;
    size_t m = 0;
    while (m < room && i < a.rows() && j < b.rows()) {
        const int c = compare(a, i, b, j, a.columns());
        const bool right = c > 0;
        sel[m] = uint32_t((right ? j : i) << 1 | right);
        Word w = c <= 0 ? Word(a.weights()[i]) : 0;
        w += c >= 0 ? Word(b.weights()[j]) : 0;
        weights[m] = int64_t(w);
        i += c <= 0;
        j += c >= 0;
        m += w != 0;
    }
    auto rest = [&](size_t side, BatchView from, size_t& row) {
        const size_t n = std::min(room - m, from.rows() - row);
        for (size_t r = 0; r < n; r++) {
            sel[m + r] = uint32_t((row + r) << 1 | side);
        }
        std::copy_n(from.weights() + row, n, weights + m);
        m += n;
        row += n;
    };
    if (j == b.rows()) {
        rest(0, a, i);
    }
    if (i == a.rows()) {
        rest(1, b, j);
    }
    at_[0] = i;
    at_[1] = j;
    for (size_t c = 0; c < out.columns(); c++) {
        const Word* const from[2] = {a.column(c), b.column(c)};
        Word* const to = out.column(c) + at;
        for (size_t r = 0; r < m; r++) {
            to[r] = from[sel[r] & 1][sel[r] >> 1];
        }
    }
    return m;
}

namespace {

Expected<void> check_rows(BatchView a, BatchView b)
{
    if (std::max(a.rows(), b.rows()) > UINT32_MAX >> 1) {
        return make_error(ErrorCode::UNSUPPORTED, "a merge of {} and {} rows: more than 2^31 - 1", a.rows(), b.rows());
    }
    return {};
}

// Two runs are merged as they are asked for; more are sorted together at once, which costs
// the same however many they are.
class MergeNode final: public Node {
public:
    explicit MergeNode(size_t columns): Node(1), columns_(columns), sorter_(columns) {}

    size_t ports() const noexcept override { return 1; }
    size_t columns_in(size_t) const noexcept override { return columns_; }
    size_t columns_out() const noexcept override { return columns_; }

private:
    Expected<bool> fill(Frame out) override
    {
        const auto in = input(0);
        if (!started_) {
            started_ = true;
            if (in.size() > 2) {
                LOGOS_TRY_VOID(sorter_.run(in));
            }
            else {
                if (!none_) {
                    LOGOS_TRY(none_, Batch::make(columns_, 0));
                }
                const BatchView a = in.empty() ? none_.view() : in[0];
                const BatchView b = in.size() < 2 ? none_.view() : in[1];
                LOGOS_TRY_VOID(check_rows(a, b));
                merger_.start(a, b);
            }
        }
        if (in.size() > 2) {
            const size_t n = std::min(out.capacity(), sorter_.rows() - at_);
            sorter_.copy(at_, n, out, 0);
            out.set_rows(n);
            at_ += n;
            return at_ < sorter_.rows();
        }
        const size_t n = merger_.next(out.capacity(), out, 0);
        out.set_rows(n);
        return n == out.capacity();
    }
    void restart() noexcept override
    {
        started_ = false;
        at_ = 0;
        sorter_.clear();
    }

    size_t columns_;
    Sorter sorter_;
    Merger merger_;
    Batch none_;
    bool started_{};
    size_t at_{};
};

}

Expected<Batch> copy_of(BatchView from)
{
    LOGOS_TRY(auto b, Batch::make(from.columns(), from.rows(), Batch::Fill::raw));
    fill(b.frame(), from);
    return b;
}

Expected<Batch> merged(BatchView a, BatchView b)
{
    LOGOS_TRY_VOID(check_rows(a, b));
    Merger m;
    m.start(a, b);
    LOGOS_TRY(auto out, Batch::make(a.columns(), a.rows() + b.rows(), Batch::Fill::raw));
    const size_t n = m.next(a.rows() + b.rows(), out.frame(), 0);
    out.frame().set_rows(n);
    return n == a.rows() + b.rows() ? Expected<Batch>(std::move(out)) : copy_of(out.view());
}

std::unique_ptr<Node> make_merge(size_t columns)
{
    return std::make_unique<MergeNode>(columns);
}

}
