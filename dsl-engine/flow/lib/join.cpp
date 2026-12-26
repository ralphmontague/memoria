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

namespace {

// Each batch of the left with each of the right, in the order they came; within a pair, by
// the key, then the left's row, then the right's.
class JoinNode final: public Node {
public:
    JoinNode(size_t left, size_t right, size_t key, std::vector<uint32_t> out):
        Node(2), columns_{left, right}, key_(key), out_(std::move(out))
    {}

    size_t ports() const noexcept override { return 2; }
    size_t columns_in(size_t port) const noexcept override { return columns_[port]; }
    size_t columns_out() const noexcept override { return out_.size(); }

private:
    Expected<bool> fill(Frame out) override
    {
        const auto left = input(0), right = input(1);
        const size_t room = out.capacity();
        size_t done = 0;
        if (right.empty()) {
            return false;
        }
        Room rows;                              // for the pairs chosen, once there is one
        for (; l_ < left.size(); r_ = 0, l_++) {
            for (; r_ < right.size(); r_++) {
                const BatchView a = left[l_], b = right[r_];
                if (std::max(a.rows(), b.rows()) > UINT32_MAX) {
                    return make_error(ErrorCode::UNSUPPORTED, "a join of batches of {} and {} rows: more than 2^32 - 1",
                                      a.rows(), b.rows());
                }
                const size_t n = choose(a, b, room - done, rows);
                copy(a, b, n, out, done);
                done += n;
                out.set_rows(done);
                if (done == room) {
                    return true;
                }
                i_ = i_end_ = j_ = j_from_ = j_to_ = 0;
            }
        }
        return false;
    }

    // Pairs of rows from where the last call stopped, `room` at most; fewer when the
    // batches have no more.
    size_t choose(BatchView a, BatchView b, size_t room, Room& rows)
    {
        size_t m = 0;
        while (m < room) {
            if (i_ == i_end_) {                     // a new key
                j_from_ = j_to_;
                for (;;) {
                    if (i_ >= a.rows() || j_from_ >= b.rows()) {
                        return m;
                    }
                    const int c = compare(a, i_, b, j_from_, key_);
                    if (c == 0) {
                        break;
                    }
                    if (c < 0) {
                        i_ = seek(a, i_, b, j_from_, key_, false, a.rows() / b.rows() / 2);
                    }
                    else {
                        j_from_ = seek(b, j_from_, a, i_, key_, false, b.rows() / a.rows() / 2);
                    }
                }
                i_end_ = seek(a, i_ + 1, b, j_from_, key_, true);
                j_to_ = seek(b, j_from_ + 1, a, i_, key_, true);
                j_ = j_from_;
            }
            if (!rows) {
                rows.take(room);
                a_rows_ = rows.as<uint32_t>();
                b_rows_ = a_rows_ + room;
            }
            const size_t n = std::min(room - m, j_to_ - j_);
            for (size_t r = 0; r < n; r++) {
                a_rows_[m + r] = uint32_t(i_);
                b_rows_[m + r] = uint32_t(j_ + r);
            }
            m += n;
            j_ += n;
            if (j_ == j_to_) {
                j_ = j_from_;
                i_++;
            }
        }
        return m;
    }

    void copy(BatchView a, BatchView b, size_t n, Frame out, size_t at) const noexcept
    {
        for (size_t c = 0; c < out_.size(); c++) {
            const bool left = out_[c] < columns_[0];
            gather(out.column(c) + at, left ? a.column(out_[c]) : b.column(out_[c] - columns_[0]),
                   left ? a_rows_ : b_rows_, n);
        }
        int64_t* w = out.weights() + at;
        for (size_t r = 0; r < n; r++) {
            w[r] = int64_t(Word(a.weights()[a_rows_[r]]) * Word(b.weights()[b_rows_[r]]));
        }
    }

    void restart() noexcept override { l_ = r_ = i_ = i_end_ = j_ = j_from_ = j_to_ = 0; }

    size_t columns_[2];
    size_t key_;
    std::vector<uint32_t> out_;
    size_t l_{}, r_{};                      // the batches
    size_t i_{}, i_end_{};                  // the left's rows of the key not yet done
    size_t j_{}, j_from_{}, j_to_{};        // the right's rows of the key, and the next
    uint32_t* a_rows_{};                    // the pairs chosen, while `fill` runs
    uint32_t* b_rows_{};
};

}

std::unique_ptr<Node> make_join(size_t left, size_t right, size_t key, std::vector<uint32_t> out)
{
    return std::make_unique<JoinNode>(left, right, key, std::move(out));
}

}
