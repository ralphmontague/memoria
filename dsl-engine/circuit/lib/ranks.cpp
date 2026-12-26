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

#include "ranks.hpp"

#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <unordered_map>

namespace memoria::circuit {

Ranks Ranks::on(const Ranks& base)
{
    Ranks r;
    r.rank_ = decltype(rank_)::on(base.rank_);
    r.at_ = decltype(at_)::on(base.at_);
    r.reads_ = decltype(reads_)::on(base.reads_);
    r.read_by_ = decltype(read_by_)::on(base.read_by_);
    return r;
}

size_t Ranks::add()
{
    const size_t id = rank_.size();
    const auto last = [&] { return std::prev(at_.end())->first; };
    if (!at_.empty() && last() + STEP >= SPACE) {
        make_room(last(), 1);
    }
    rank_.push_back(at_.empty() ? SPACE / 2 : last() + std::min(STEP, (SPACE - last()) / 2));
    at_.emplace(rank_.back(), id);
    reads_.emplace_back();
    read_by_.emplace_back();
    return id;
}

void Ranks::use(size_t head, size_t read)
{
    const bool fresh = ++reads_.change(head)[read] == 1;
    ++read_by_.change(read)[head];
    if (fresh && !circle_ && rank_[read] >= rank_[head]) {
        place(head, read);
    }
}

void Ranks::unuse(size_t head, size_t read)
{
    if (!reads_[head].contains(read)) {
        return;
    }
    for (const auto& [uses, key]: {std::pair{&reads_.change(head), read}, std::pair{&read_by_.change(read), head}}) {
        if (--uses->change(key) == 0) {
            uses->erase(key);
        }
    }
}

std::vector<size_t> Ranks::on_circles_with(size_t relation) const
{
    std::vector<size_t> out;
    std::unordered_map<size_t, bool> found{{relation, false}};      // what follows it: whether it follows that too
    std::vector<size_t> todo{relation};
    while (!todo.empty()) {
        const size_t x = todo.back();
        todo.pop_back();
        for (const auto& [next, n]: read_by_[x]) {
            if (found.emplace(next, false).second) {
                todo.push_back(next);
            }
        }
    }
    todo.push_back(relation);
    found[relation] = true;
    while (!todo.empty()) {
        const size_t x = todo.back();
        todo.pop_back();
        out.push_back(x);
        for (const auto& [next, n]: reads_[x]) {
            const auto it = found.find(next);
            if (it != found.end() && !std::exchange(it->second, true)) {
                todo.push_back(next);
            }
        }
    }
    std::ranges::sort(out);
    return out;
}

// Only what follows `head`, up to the rank of `read`, and what `read` follows, down to that of `head`, can be out of
// order. Either whole says whether there is a circle, and may go to the other's side alone: the smaller will do. A chain
// of rules, each of the relation that the one before reads, is so a use looked at for each and not all before it.
void Ranks::place(size_t head, size_t read)
{
    if (head == read) {
        circle_ = {head};
        return;
    }
    struct Side {
        const ee::OverVector<Uses>& next;
        std::unordered_map<size_t, size_t> by{};                    // by which it was found
        std::vector<size_t> found{};
        size_t i{};
        Uses::const_iterator at{};

        void start(size_t r)
        {
            by.emplace(r, r);
            found.push_back(r);
            at = next[r].begin();
        }
        // The next use; none: all are seen.
        std::optional<size_t> use()
        {
            while (at == next[found[i]].end()) {
                if (++i == found.size()) {
                    return {};
                }
                at = next[found[i]].begin();
            }
            return (at++)->first;
        }
    };
    const size_t low = rank_[head], high = rank_[read];
    Side after{read_by_}, before{reads_};
    after.start(head);
    before.start(read);
    for (;;) {
        for (Side* const side: {&before, &after}) {
            const bool down = side == &before;
            const size_t end = down ? head : read;
            const auto next = side->use();
            if (!next) {
                return move(std::move(side->found), end, !down);
            }
            looked_at_++;
            if (down ? rank_[*next] < low : rank_[*next] > high) {
                continue;
            }
            if (side->by.emplace(*next, side->found[side->i]).second) {
                side->found.push_back(*next);
            }
            if (*next != end) {
                continue;
            }
            // read reads .. reads head, which reads `read`.
            std::vector<size_t> c;
            for (size_t r = end; c.empty() || r != c.back(); r = side->by.at(r)) {
                c.push_back(r);
            }
            if (down) {
                std::ranges::reverse(c);                            // from `read` to head; each reads the next
            }
            circle_ = std::move(c);
            return;
        }
    }
}

void Ranks::set(size_t relation, size_t rank)
{
    moved_.emplace_back(relation, rank_[relation]);
    rank_.change(relation) = rank;
    at_.emplace(rank, relation);
}

void Ranks::move(std::vector<size_t> what, size_t to, bool above)
{
    std::ranges::sort(what, {}, [&](size_t r) { return rank_[r]; });
    const size_t n = what.size();
    for (const size_t r: what) {
        at_.erase(rank_[r]);
    }
    for (;;) {
        // The room between it and its neighbour; at either end as much as is asked.
        auto it = at_.lower_bound(rank_[to]);
        size_t from, step;
        if (above) {
            from = rank_[to];
            step = ++it == at_.end() ? std::min(STEP, (SPACE - from) / (n + 1)) : (it->first - from) / (n + 1);
        }
        else if (it == at_.begin()) {
            step = std::min(STEP, rank_[to] / (n + 1));
            from = rank_[to] - step * (n + 1);
        }
        else {
            from = std::prev(it)->first;
            step = (rank_[to] - from) / (n + 1);
        }
        if (step > 0) {
            for (size_t i = 0; i < n; i++) {
                set(what[i], from + step * (i + 1));
            }
            return;
        }
        make_room(rank_[to], n);
    }
}

// Spreads the ranks about this one evenly, in the least part of the space that is not full: so a move
// costs the logarithm of all, taken together (Bender and others, "Two simplified algorithms for
// maintaining order in a list").
void Ranks::make_room(size_t at, size_t n)
{
    double full = 1;
    for (size_t width = 2; width <= SPACE; width *= 2) {
        full *= 1.5;
        const size_t base = at / width * width;
        const auto from = at_.lower_bound(base), to = at_.lower_bound(base + width);
        const auto count = size_t(std::distance(from, to));
        if ((double(count) > full && width < SPACE) || width / (count + 1) <= n + 1) {
            continue;
        }
        std::vector<size_t> all;
        for (auto i = from; i != to; ++i) {
            all.push_back(i->second);
        }
        for (const size_t r: all) {
            at_.erase(rank_[r]);
        }
        for (size_t i = 0; i < all.size(); i++) {
            set(all[i], base + width / (count + 1) * (i + 1));
        }
        return;
    }
    std::abort();                                                   // more relations than there are ranks
}

}
