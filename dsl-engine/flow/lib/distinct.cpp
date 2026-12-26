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

class DistinctNode final: public Node {
public:
    explicit DistinctNode(size_t columns): Node(2), columns_(columns) {}

    size_t ports() const noexcept override { return 2; }
    size_t columns_in(size_t) const noexcept override { return columns_; }
    size_t columns_out() const noexcept override { return columns_; }

private:
    Expected<bool> fill(Frame out) override
    {
        const auto in = input(0);
        if (in.empty()) {
            return false;
        }
        if (in.size() > 1) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "Distinct takes one batch of changes, not {}", in.size());
        }
        const BatchView change = in[0];
        const auto counts = input(1);
        at_.resize(counts.size());
        const Room chosen((out.capacity() + 1) / 2);
        uint32_t* const sel = chosen.as<uint32_t>();
        size_t n = 0;
        for (; row_ < change.rows() && n < out.capacity(); row_++) {
            Word before = 0;
            for (size_t r = 0; r < counts.size(); r++) {
                const BatchView run = counts[r];
                at_[r] = seek(run, at_[r], change, row_, columns_, false, run.rows() / change.rows() / 2);
                if (at_[r] < run.rows() && compare(run, at_[r], change, row_, columns_) == 0) {
                    before += Word(run.weights()[at_[r]]);
                }
            }
            const bool was = int64_t(before) > 0, is = int64_t(before + Word(change.weights()[row_])) > 0;
            if (was != is) {
                sel[n] = uint32_t(row_);
                out.weights()[n++] = is ? 1 : -1;
            }
        }
        for (size_t c = 0; c < columns_; c++) {
            gather(out.column(c), change.column(c), sel, n);
        }
        out.set_rows(n);
        return row_ < change.rows();
    }

    void restart() noexcept override
    {
        row_ = 0;
        at_.clear();
    }

    size_t columns_;
    size_t row_{};
    std::vector<size_t> at_;              // in each run of the counts: past the rows before
};

}

std::unique_ptr<Node> make_distinct(size_t columns)
{
    return std::make_unique<DistinctNode>(columns);
}

}
