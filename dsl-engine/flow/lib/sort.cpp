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
#include <numeric>
#include <utility>

namespace memoria::flow {

namespace {

// Under this many rows a comparison sort does less work than the counts of a radix sort.
constexpr size_t RADIX_FROM = 256;
// From this many on, digits of 11 bits: fewer passes pay for the longer counts.
constexpr size_t WIDE_DIGITS_FROM = 1 << 14;

}

void Sorter::load(std::span<const BatchView> in, size_t n)
{
    n_ = n;
    if (in.size() == 1) {
        for (size_t c = 0; c < k_; c++) {
            cols_[c] = in[0].column(c);
        }
        weights_ = in[0].weights();
        return;
    }
    room_->joined.resize(n * k_);
    room_->joined_weights.resize(n);
    size_t at = 0;
    for (const auto& b: in) {
        for (size_t c = 0; c < k_; c++) {
            std::copy_n(b.column(c), b.rows(), room_->joined.data() + c * n + at);
        }
        std::copy_n(b.weights(), b.rows(), room_->joined_weights.data() + at);
        at += b.rows();
    }
    for (size_t c = 0; c < k_; c++) {
        cols_[c] = room_->joined.data() + c * n;
    }
    weights_ = room_->joined_weights.data();
}

// Neighbouring columns share a key while their values' ranges fit in a word: symbols and
// small integers, two or three to a key.
void Sorter::plan()
{
    keys_.clear();
    varying_.clear();
    for (size_t c = 0; c < k_; c++) {
        Word lo = ~Word{0}, hi = 0;
        for (size_t i = 0; i < n_; i++) {
            lo = std::min(lo, cols_[c][i]);
            hi = std::max(hi, cols_[c][i]);
        }
        const unsigned bits = unsigned(std::bit_width(hi - lo));
        if (bits == 0) {
            continue;
        }
        varying_.push_back(c);
        if (keys_.empty() || keys_.back().bits + bits > 64) {
            keys_.emplace_back();
        }
        Key& key = keys_.back();
        for (auto& p: key.parts) {
            p.shift += bits;
        }
        key.parts.push_back(Part{c, lo, 0});
        key.bits += bits;
    }
}

void Sorter::pack(const Key& key)
{
    room_->packed.assign(n_, 0);
    for (const auto& p: key.parts) {
        const Word* col = cols_[p.column];
        if (room_->perm.empty()) {
            for (size_t i = 0; i < n_; i++) {
                room_->packed[i] |= (col[i] - p.min) << p.shift;
            }
        }
        else {
            for (size_t i = 0; i < n_; i++) {
                room_->packed[i] |= (col[room_->perm[i]] - p.min) << p.shift;
            }
        }
    }
}

// Sorts by the `bits` bits from `low` up; elements equal in them keep their order (their
// place is a part of the element, below).
template <typename T>
void Sorter::order(std::vector<T>& a, std::vector<T>& tmp, unsigned low, unsigned bits)
{
    auto word = [](const T& e) -> Word {
        if constexpr (std::is_same_v<T, Word>) {
            return e;
        }
        else {
            return e.key;
        }
    };
    if (a.size() < RADIX_FROM) {
        std::sort(a.begin(), a.end(), [](const T& x, const T& y) {
            if constexpr (std::is_same_v<T, Word>) {
                return x < y;
            }
            else {
                return x.key != y.key ? x.key < y.key : x.at < y.at;
            }
        });
        return;
    }
    const unsigned digit = a.size() < WIDE_DIGITS_FROM ? 8 : 11;
    const size_t passes = (bits + digit - 1) / digit;
    const Word mask = (Word{1} << digit) - 1;
    room_->counts.assign(passes << digit, 0);
    uint32_t* const counts = room_->counts.data();
    for (const T& e: a) {
        Word w = word(e) >> low;
        for (size_t p = 0; p < passes; p++, w >>= digit) {
            counts[p << digit | (w & mask)]++;
        }
    }
    tmp.resize(a.size());
    for (size_t p = 0; p < passes; p++) {
        uint32_t* const count = counts + (p << digit);
        const unsigned shift = low + unsigned(p) * digit;
        if (count[(word(a[0]) >> shift) & mask] == a.size()) {
            continue;
        }
        uint32_t sum = 0;
        for (size_t d = 0; d <= mask; d++) {
            sum += std::exchange(count[d], sum);
        }
        T* const to = tmp.data();
        for (const T& e: a) {
            to[count[(word(e) >> shift) & mask]++] = e;
        }
        a.swap(tmp);
    }
}

bool Sorter::same(uint32_t a, uint32_t b) const noexcept
{
    for (size_t c: varying_) {
        if (cols_[c][a] != cols_[c][b]) {
            return false;
        }
    }
    return true;
}

// The rows are in order in `room_->perm`; `same(i)`: row i is equal to the one before it.
template <typename Same>
void Sorter::consolidate(Same&& same)
{
    room_->sel.resize(n_);
    room_->sums.resize(n_);
    size_t m = 0;
    for (size_t i = 0; i < n_;) {
        const uint32_t row = room_->perm[i];
        int64_t sum = weights_[row];
        for (i++; i < n_ && same(i); i++) {
            sum = int64_t(Word(sum) + Word(weights_[room_->perm[i]]));
        }
        room_->sel[m] = row;
        room_->sums[m] = sum;
        m += sum != 0;
    }
    room_->sel.resize(m);
    room_->sums.resize(m);
}

Expected<void> Sorter::run(std::span<const BatchView> in)
{
    if (!room_) {
        room_ = take_sort_room();
    }
    size_t n = 0;
    for (const auto& b: in) {
        n += b.rows();
    }
    if (n > UINT32_MAX) {
        return make_error(ErrorCode::UNSUPPORTED, "a sort of {} rows: more than 2^32 - 1", n);
    }
    room_->sel.clear();
    room_->sums.clear();
    if (n == 0) {
        return {};
    }
    load(in, n);
    plan();
    room_->perm.clear();
    const unsigned place = unsigned(std::bit_width(n - 1));
    // From the last key to the first, each sort keeping the order of the one before.
    for (size_t i = keys_.size(); i-- > 0;) {
        const Key& key = keys_[i];
        pack(key);
        room_->perm_tmp.resize(n);
        if (key.bits + place <= 64) {
            room_->narrow.resize(n);
            for (size_t r = 0; r < n; r++) {
                room_->narrow[r] = room_->packed[r] << place | r;
            }
            order(room_->narrow, room_->narrow_tmp, place, key.bits);
            const Word mask = (Word{1} << place) - 1;
            for (size_t r = 0; r < n; r++) {
                const auto at = uint32_t(room_->narrow[r] & mask);
                room_->perm_tmp[r] = room_->perm.empty() ? at : room_->perm[at];
            }
        }
        else {
            room_->wide.resize(n);
            for (size_t r = 0; r < n; r++) {
                room_->wide[r] = Wide{room_->packed[r], uint32_t(r)};
            }
            order(room_->wide, room_->wide_tmp, 0, key.bits);
            for (size_t r = 0; r < n; r++) {
                room_->perm_tmp[r] = room_->perm.empty() ? room_->wide[r].at : room_->perm[room_->wide[r].at];
            }
        }
        room_->perm.swap(room_->perm_tmp);
    }
    if (keys_.empty()) {          // all the rows are equal
        room_->perm.resize(n);
        std::iota(room_->perm.begin(), room_->perm.end(), 0u);
        consolidate([](size_t) { return true; });
    }
    else if (keys_.size() > 1) {
        consolidate([&](size_t i) { return same(room_->perm[i - 1], room_->perm[i]); });
    }
    else if (keys_[0].bits + place <= 64) {
        consolidate([&](size_t i) { return (room_->narrow[i - 1] ^ room_->narrow[i]) >> place == 0; });
    }
    else {
        consolidate([&](size_t i) { return room_->wide[i - 1].key == room_->wide[i].key; });
    }
    return {};
}

void Sorter::copy(size_t from, size_t n, Frame out, size_t at) const noexcept
{
    for (size_t c = 0; c < k_; c++) {
        gather(out.column(c) + at, cols_[c], room_->sel.data() + from, n);
    }
    std::copy_n(room_->sums.data() + from, n, out.weights() + at);
}

Expected<Batch> sorted(std::span<const BatchView> in, size_t columns)
{
    Sorter s(columns);
    LOGOS_TRY_VOID(s.run(in));
    LOGOS_TRY(auto out, Batch::make(columns, s.rows(), Batch::Fill::raw));
    s.copy(0, s.rows(), out.frame(), 0);
    out.frame().set_rows(s.rows());
    return out;
}

namespace {

class SortNode final: public Node {
public:
    explicit SortNode(size_t columns): Node(1), columns_(columns), sorter_(columns) {}

    size_t ports() const noexcept override { return 1; }
    size_t columns_in(size_t) const noexcept override { return columns_; }
    size_t columns_out() const noexcept override { return columns_; }

private:
    Expected<bool> fill(Frame out) override
    {
        if (!ran_) {
            LOGOS_TRY_VOID(sorter_.run(input(0)));
            ran_ = true;
        }
        const size_t n = std::min(out.capacity(), sorter_.rows() - at_);
        sorter_.copy(at_, n, out, 0);
        out.set_rows(n);
        at_ += n;
        return at_ < sorter_.rows();
    }
    void restart() noexcept override
    {
        ran_ = false;
        at_ = 0;
        sorter_.clear();
    }

    size_t columns_;
    Sorter sorter_;
    bool ran_{};
    size_t at_{};
};

}

std::unique_ptr<Node> make_sort(size_t columns)
{
    return std::make_unique<SortNode>(columns);
}

}
