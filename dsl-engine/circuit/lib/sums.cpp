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

#include "sums.hpp"

#include <algorithm>

namespace memoria::circuit {

using flow::Word;

void Sums::take(const flow::Arrangement& table)
{
    std::vector<Run> now;
    for (const auto& r: table.runs()) {
        const auto had = r.number ? std::ranges::find(runs_, r.number, &Run::number) : runs_.end();
        Run run{r.number, r.rows, had == runs_.end() ? nullptr : had->sums};
        if (!run.sums) {
            auto sums = std::make_shared<std::vector<uint64_t>>();
            sums->reserve(r.rows.rows() + 1);
            uint64_t sum = 0;
            sums->push_back(0);
            for (size_t i = 0; i < r.rows.rows(); i++) {
                sums->push_back(sum += uint64_t(r.rows.weights()[i]));
            }
            run.sums = std::move(sums);
        }
        now.push_back(std::move(run));
    }
    runs_ = std::move(now);
}

size_t Sums::before(const Run& r, size_t from, size_t to, size_t first, std::span<const Word> cells, bool with) noexcept
{
    while (from < to) {
        const size_t mid = from + (to - from) / 2;
        std::strong_ordering is = std::strong_ordering::equal;
        for (size_t c = 0; c < cells.size() && is == 0; c++) {
            is = r.rows.column(first + c)[mid] <=> cells[c];
        }
        if (is < 0 || (with && is == 0)) {
            from = mid + 1;
        }
        else {
            to = mid;
        }
    }
    return from;
}

uint64_t Sums::group(std::span<const Word> key)
{
    key_ = key.size();
    uint64_t sum = 0;
    for (Run& r: runs_) {
        r.from = before(r, 0, r.rows.rows(), 0, key, false);
        r.to = before(r, r.from, r.rows.rows(), 0, key, true);
        sum += (*r.sums)[r.to] - (*r.sums)[r.from];
    }
    return sum;
}

Sums::Found Sums::at(uint64_t at)
{
    struct Left {
        size_t from, to;
    };
    std::vector<Left> left;
    for (const Run& r: runs_) {
        left.push_back({r.from, r.to});
    }
    Found out;
    std::vector<Left> cut(left.size());
    // The row in the middle of the longest range, looked for in the others: it is the one, or what is not after it goes, or what is not before.
    for (;;) {
        const auto longest = size_t(std::ranges::max_element(left, {}, [](const Left& l) { return l.to - l.from; }) - left.begin());
        const flow::BatchView& rows = runs_[longest].rows;
        const size_t mid = left[longest].from + (left[longest].to - left[longest].from) / 2;
        out.cells.clear();
        for (size_t c = key_; c < rows.columns(); c++) {
            out.cells.push_back(rows.column(c)[mid]);
        }
        uint64_t less = 0, own = 0;
        for (size_t i = 0; i < runs_.size(); i++) {
            const Run& r = runs_[i];
            cut[i].from = before(r, left[i].from, left[i].to, key_, out.cells, false);
            cut[i].to = before(r, cut[i].from, left[i].to, key_, out.cells, true);
            less += (*r.sums)[cut[i].from] - (*r.sums)[left[i].from];
            own += (*r.sums)[cut[i].to] - (*r.sums)[cut[i].from];
        }
        if (at >= less && at - less < own) {
            out.weight = int64_t(own);
            return out;
        }
        for (size_t i = 0; i < runs_.size(); i++) {
            (at < less ? left[i].to : left[i].from) = at < less ? cut[i].from : cut[i].to;
        }
        if (at >= less) {
            at -= less + own;
        }
    }
}

size_t Sums::bytes() const noexcept
{
    size_t n = 0;
    for (const Run& r: runs_) {
        n += r.sums->capacity() * sizeof(uint64_t);
    }
    return n;
}

}
