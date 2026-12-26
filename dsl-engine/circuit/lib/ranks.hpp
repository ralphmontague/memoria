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

#pragma once

// The order of the relations (docs/datalog-program-design.md, section 2): a relation's rank is
// above those of the relations its rules read. A new use against it is searched from both its ends
// at once, and the end whose search is done first goes to the other's side.

#include <memoria/ee/over.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace memoria::circuit {

class Ranks {
public:
    static constexpr size_t SPACE = size_t{1} << 43;                // ranks are below it, with room between them

    using Uses = ee::OverMap<size_t, uint64_t>;                     // relations, and how many times

    Ranks() = default;
    // Those of `base`, which it does not change (docs/datalog-memory-design.md, 5).
    static Ranks on(const Ranks& base);

    // A relation more, its rank above all.
    size_t add();
    size_t size() const noexcept { return rank_.size(); }
    size_t operator[](size_t relation) const noexcept { return rank_[relation]; }

    // A rule of `head` more reads `read`. Where that closes a circle the ranks do not agree with
    // the uses until as many are taken away as were added since.
    void use(size_t head, size_t read);
    void unuse(size_t head, size_t read);

    // The circle the first such use closed: each relation reads the next, the last the first.
    const std::optional<std::vector<size_t>>& circle() const noexcept { return circle_; }
    void forget_circle() noexcept { circle_.reset(); }
    // All that lie on circles with it, itself among them, whatever the ranks say. In order.
    std::vector<size_t> on_circles_with(size_t relation) const;
    const Uses& reads(size_t relation) const noexcept { return reads_[relation]; }
    const Uses& read_by(size_t relation) const noexcept { return read_by_[relation]; }

    // The relations whose ranks changed since the last call, with the ranks they had before.
    std::vector<std::pair<size_t, size_t>> moved() { return std::exchange(moved_, {}); }
    // The uses looked at, in all.
    uint64_t looked_at() const noexcept { return looked_at_; }

private:
    static constexpr size_t STEP = size_t{1} << 16;

    ee::OverVector<size_t> rank_;
    ee::OverMap<size_t, size_t> at_;                                // by rank
    ee::OverVector<Uses> reads_, read_by_;
    std::vector<std::pair<size_t, size_t>> moved_;
    std::optional<std::vector<size_t>> circle_;
    uint64_t looked_at_{};

    void place(size_t head, size_t read);
    // Them, in their order, right above or right below another.
    void move(std::vector<size_t> what, size_t to, bool above);
    void make_room(size_t at, size_t n);
    void set(size_t relation, size_t rank);
};

}
