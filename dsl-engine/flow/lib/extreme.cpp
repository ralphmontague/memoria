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

namespace memoria::flow {

namespace {

// Each group's place in each run, then the runs' heads (or tails) against one another until a
// row is there whose weights sum above 0.
class ExtremeNode final: public Node {
public:
    ExtremeNode(size_t columns, size_t key, bool last): Node(2), columns_(columns), key_(key), last_(last) {}

    size_t ports() const noexcept override { return 2; }
    size_t columns_in(size_t port) const noexcept override { return port == 0 ? key_ : columns_; }
    size_t columns_out() const noexcept override { return columns_; }

private:
    Expected<bool> fill(Frame out) override
    {
        const auto groups = input(0), runs = input(1);
        at_.resize(runs.size());
        end_.resize(runs.size());
        size_t n = 0;
        for (; batch_ < groups.size(); batch_++, row_ = 0) {
            const BatchView g = groups[batch_];
            for (; row_ < g.rows(); row_++) {
                if (n == out.capacity()) {
                    return true;
                }
                for (size_t r = 0; r < runs.size(); r++) {
                    at_[r] = seek(runs[r], at_[r], g, row_, key_, false, runs[r].rows() / g.rows() / 2);
                    end_[r] = seek(runs[r], at_[r], g, row_, key_, true);
                }
                if (const auto run = choose(runs)) {
                    for (size_t c = 0; c < columns_; c++) {
                        out.column(c)[n] = runs[*run].column(c)[chosen_];
                    }
                    out.weights()[n++] = 1;
                    out.set_rows(n);
                }
            }
        }
        return false;
    }

    // The run that has the group's first or last row that is there, at `chosen_`.
    std::optional<size_t> choose(std::span<const BatchView> runs) noexcept
    {
        for (;;) {
            std::optional<size_t> best;
            for (size_t r = 0; r < runs.size(); r++) {
                if (at_[r] == end_[r]) {
                    continue;
                }
                const size_t row = last_ ? end_[r] - 1 : at_[r];
                const int c = best ? compare(runs[r], row, runs[*best], chosen_, columns_) : 0;
                if (!best || (last_ ? c > 0 : c < 0)) {
                    best = r;
                    chosen_ = row;
                }
            }
            if (!best) {
                return best;
            }
            Word weight = 0;
            for (size_t r = 0; r < runs.size(); r++) {
                if (at_[r] == end_[r]) {
                    continue;
                }
                const size_t row = last_ ? end_[r] - 1 : at_[r];
                if (r == *best || compare(runs[r], row, runs[*best], chosen_, columns_) == 0) {
                    weight += Word(runs[r].weights()[row]);
                    last_ ? end_[r]-- : at_[r]++;
                }
            }
            if (int64_t(weight) > 0) {
                return best;
            }
        }
    }

    void restart() noexcept override
    {
        batch_ = row_ = 0;
        at_.clear();
    }

    size_t columns_, key_;
    bool last_;
    size_t batch_{}, row_{};              // the group
    std::vector<size_t> at_, end_;        // its rows in each run, not yet passed over
    size_t chosen_{};
};

}

std::unique_ptr<Node> make_extreme(size_t columns, size_t key, bool last)
{
    return std::make_unique<ExtremeNode>(columns, key, last);
}

}
