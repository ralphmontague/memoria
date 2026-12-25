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

// Rows of batches compared and found (docs/flow-design.md, 2: sorted by all columns).

#pragma once

#include <memoria/flow/batch.hpp>

#include <algorithm>

namespace memoria::flow {

// Rows `i` of `a` and `j` of `b` by their first `key` columns: < 0, 0, > 0.
inline int compare(BatchView a, size_t i, BatchView b, size_t j, size_t key) noexcept
{
    for (size_t c = 0; c < key; c++) {
        const Word x = a.column(c)[i], y = b.column(c)[j];
        if (x != y) {
            return x < y ? -1 : 1;
        }
    }
    return 0;
}

// The first place of a sorted run of words, in [lo, hi), whose word is not less than `x`
// (`past`: is greater). `near`: how far it is expected; probes go on from there in steps that
// double, then halve.
inline size_t seek_word(const Word* run, size_t lo, size_t hi, Word x, bool past, size_t near) noexcept
{
    if (past) {
        if (x == ~Word{0}) {
            return hi;
        }
        x++;                       // greater than x: not less than x + 1
    }
    size_t at = lo + near;
    while (at < hi && run[at] < x) {
        lo = at + 1;
        near = 2 * near + 1;
        at = lo + near;
    }
    size_t n = std::min(at, hi) - lo;
    while (n > 0) {
        const size_t half = (n + 1) / 2;
        lo += run[lo + half - 1] < x ? half : 0;
        n -= half;
    }
    return lo;
}

// The first row of `b` from `from` on whose key is not less than row `i` of `a`'s (`past`:
// is greater), a column at a time: each narrows the rows to those equal in it.
inline size_t seek(BatchView b, size_t from, BatchView a, size_t i, size_t key, bool past, size_t near = 0) noexcept
{
    size_t lo = from, hi = b.rows();
    if (key == 0) {
        return past ? hi : lo;
    }
    for (size_t c = 0;; c++) {
        const Word* run = b.column(c);
        const Word x = a.column(c)[i];
        const bool last = c + 1 == key;
        lo = seek_word(run, lo, hi, x, past && last, near);
        if (last || lo == hi || run[lo] != x) {
            return lo;
        }
        hi = seek_word(run, lo + 1, hi, x, true, 0);
        near = 0;
    }
}

}
