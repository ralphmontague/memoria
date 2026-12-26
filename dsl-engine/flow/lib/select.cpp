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

#include <algorithm>

namespace memoria::flow {

namespace {

// The rows computed at once: their registers stay in the first caches.
constexpr size_t BLOCK = 1024;

template <typename Fn>
void each(Word* out, const Word* a, const Word* b, size_t n, Fn fn) noexcept
{
    for (size_t i = 0; i < n; i++) {
        out[i] = fn(a[i], b[i]);
    }
}

template <typename Fn>
void each_real(Word* out, const Word* a, const Word* b, size_t n, Fn fn) noexcept
{
    each(out, a, b, n, [&](Word x, Word y) { return word_of_real(fn(real_of_word(x), real_of_word(y))); });
}

void apply(Op op, Word* out, const Word* a, const Word* b, size_t n) noexcept
{
    switch (op) {
        case Op::eq: return each(out, a, b, n, [](Word x, Word y) { return Word(x == y); });
        case Op::ne: return each(out, a, b, n, [](Word x, Word y) { return Word(x != y); });
        case Op::lt: return each(out, a, b, n, [](Word x, Word y) { return Word(x < y); });
        case Op::le: return each(out, a, b, n, [](Word x, Word y) { return Word(x <= y); });
        case Op::band: return each(out, a, b, n, [](Word x, Word y) { return x & y; });
        case Op::bor: return each(out, a, b, n, [](Word x, Word y) { return x | y; });
        case Op::bnot: return each(out, a, a, n, [](Word x, Word) { return x ^ 1; });
        case Op::iadd: return each(out, a, b, n, [](Word x, Word y) { return (x + y) ^ SIGN; });
        case Op::isub: return each(out, a, b, n, [](Word x, Word y) { return (x - y) ^ SIGN; });
        case Op::imul: return each(out, a, b, n, [](Word x, Word y) { return ((x ^ SIGN) * (y ^ SIGN)) ^ SIGN; });
        case Op::fadd: return each_real(out, a, b, n, [](double x, double y) { return x + y; });
        case Op::fsub: return each_real(out, a, b, n, [](double x, double y) { return x - y; });
        case Op::fmul: return each_real(out, a, b, n, [](double x, double y) { return x * y; });
        case Op::fdiv: return each_real(out, a, b, n, [](double x, double y) { return x / y; });
        case Op::itof: return each(out, a, a, n, [](Word x, Word) { return word_of_real(double(int_of_word(x))); });
    }
}

class SelectNode final: public Node {
public:
    SelectNode(size_t columns, std::vector<Word> consts, std::vector<SelectOp> code, std::optional<uint32_t> keep,
               std::vector<uint32_t> out):
        Node(1), columns_(columns), consts_(std::move(consts)), code_(std::move(code)), keep_(keep), out_(std::move(out)),
        regs_(columns + consts_.size() + code_.size()), first_(columns + consts_.size())
    {}

    size_t ports() const noexcept override { return 1; }
    size_t columns_in(size_t) const noexcept override { return columns_; }
    size_t columns_out() const noexcept override { return out_.size(); }

private:
    Expected<bool> fill(Frame out) override
    {
        const auto in = input(0);
        size_t done = 0;
        for (;;) {
            if (at_ == chosen_) {
                if (!next(in)) {
                    return false;
                }
                continue;
            }
            const size_t n = std::min(out.capacity() - done, chosen_ - at_);
            const uint32_t* rows = rows_ + at_;
            for (size_t c = 0; c < out_.size(); c++) {
                gather(out.column(c) + done, regs_[out_[c]], rows, n);
            }
            const int64_t* from = in[batch_].weights() + row_ - block_;
            int64_t* w = out.weights() + done;
            for (size_t r = 0; r < n; r++) {
                w[r] = from[rows[r]];
            }
            done += n;
            at_ += n;
            out.set_rows(done);
            if (done == out.capacity()) {
                return true;
            }
        }
    }

    // The next block: its registers, and the rows of it that are kept.
    bool next(std::span<const BatchView> in) noexcept
    {
        while (batch_ < in.size() && row_ == in[batch_].rows()) {
            batch_++;
            row_ = 0;
        }
        if (batch_ == in.size()) {
            return false;
        }
        if (!room_) {
            open();
        }
        const BatchView b = in[batch_];
        const size_t n = std::min(BLOCK, b.rows() - row_);
        if (n > filled_) {
            for (size_t c = 0; c < consts_.size(); c++) {
                std::fill_n(const_cast<Word*>(regs_[columns_ + c]) + filled_, n - filled_, consts_[c]);
            }
            filled_ = n;
        }
        for (size_t c = 0; c < columns_; c++) {
            regs_[c] = b.column(c) + row_;
        }
        for (size_t i = 0; i < code_.size(); i++) {
            const auto& op = code_[i];
            apply(op.op, const_cast<Word*>(regs_[first_ + i]), regs_[op.a], regs_[op.b], n);
        }
        size_t m = 0;
        if (keep_) {
            const Word* keep = regs_[*keep_];
            for (size_t r = 0; r < n; r++) {
                rows_[m] = uint32_t(r);
                m += keep[r] != 0;
            }
        }
        else {
            for (; m < n; m++) {
                rows_[m] = uint32_t(m);
            }
        }
        row_ += n;
        block_ = n;
        chosen_ = m;
        at_ = 0;
        return true;
    }

    // The registers of the constants and the operations, and the rows kept: the thread's, till `restart`.
    void open()
    {
        const size_t own = regs_.size() - columns_;
        room_.take(own * BLOCK + BLOCK / 2);
        for (size_t r = 0; r < own; r++) {
            regs_[columns_ + r] = room_.as(r * BLOCK);
        }
        rows_ = room_.as<uint32_t>(own * BLOCK);
        filled_ = 0;
    }

    void restart() noexcept override
    {
        room_.give();
        batch_ = row_ = block_ = chosen_ = at_ = 0;
    }

    size_t columns_;
    std::vector<Word> consts_;
    std::vector<SelectOp> code_;
    std::optional<uint32_t> keep_;
    std::vector<uint32_t> out_;
    std::vector<const Word*> regs_;
    Room room_;
    uint32_t* rows_{};                      // the block's rows that are kept
    size_t filled_{};                       // how far the constants' registers are
    size_t first_{};                        // the first operation's register
    size_t batch_{}, row_{};                // the row after the block
    size_t block_{}, chosen_{}, at_{};      // its rows, those kept, those given out
};

}

std::unique_ptr<Node> make_select(size_t columns, std::vector<Word> consts, std::vector<SelectOp> code,
                                  std::optional<uint32_t> keep, std::vector<uint32_t> out)
{
    return std::make_unique<SelectNode>(columns, std::move(consts), std::move(code), keep, std::move(out));
}

}
