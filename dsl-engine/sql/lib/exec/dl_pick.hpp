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

// Datalog's `lot` and `pick` (docs/deem-values-design.md, 2; docs/deem-pick-design.md) over an executor's values.

#pragma once

#include "compile.hpp"

#include <memoria/ee/chance.hpp>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace memoria::sql {

// What a value says goes into a lot.
inline void lot_of(ee::Lot& lot, const Value& v) noexcept
{
    if (v.type == TypeId::text) lot.text(v.s);
    else if (v.type == TypeId::float8) lot.real(v.f);
    else if (v.type == TypeId::ubigint) lot.unsigned_(uint64_t(v.i));
    else lot.number(v.i);
}

// The rows of a `pick`, till all of the group are there.
struct Picking {
    struct Drawn {
        uint64_t hash;
        int64_t weight;
        Row is;
        std::vector<std::unique_ptr<std::string>> bytes;        // of texts
    };
    int64_t by{};
    std::vector<Drawn> rows;

    // The row where the running sum passes the number, with the weight of its like together. None, and nothing can be drawn.
    const Drawn* draw();
};

inline const Picking::Drawn* Picking::draw()
{
    std::ranges::sort(rows, [](const Drawn& a, const Drawn& b) {
        if (a.hash != b.hash) return a.hash < b.hash;
        for (size_t i = 0; i < a.is.size(); i++) {
            if (const int c = compare(a.is[i], b.is[i])) return c < 0;
        }
        return false;
    });
    uint64_t sum = 0;
    size_t n = 0;
    for (size_t i = 0; i < rows.size(); i++) {
        sum += uint64_t(rows[i].weight);
        if (n && rows[n - 1].hash == rows[i].hash && std::ranges::equal(rows[n - 1].is, rows[i].is, [](const Value& x, const Value& y) { return compare(x, y) == 0; })) {
            rows[n - 1].weight += rows[i].weight;
            continue;
        }
        if (n != i) rows[n] = std::move(rows[i]);
        n++;
    }
    rows.resize(n);
    uint64_t at = ee::pick_below(by, sum);
    for (const Drawn& d: rows) {
        if (at < uint64_t(d.weight)) return &d;
        at -= uint64_t(d.weight);
    }
    return nullptr;
}

}
