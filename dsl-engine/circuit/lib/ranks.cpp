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
#include <unordered_map>

namespace memoria::circuit {

size_t Ranks::add()
{
    rank_.push_back(rank_.size());
    reads_.emplace_back();
    read_by_.emplace_back();
    return rank_.size() - 1;
}

void Ranks::use(size_t head, size_t read)
{
    const bool fresh = ++reads_[head][read] == 1;
    ++read_by_[read][head];
    if (fresh && !circle_ && rank_[read] >= rank_[head]) {
        place(head, read);
    }
}

void Ranks::unuse(size_t head, size_t read)
{
    for (const auto& [uses, key]: {std::pair{&reads_[head], read}, std::pair{&read_by_[read], head}}) {
        const auto it = uses->find(key);
        if (it != uses->end() && --it->second == 0) {
            uses->erase(it);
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

// Only what follows `head`, up to the rank of `read`, and what `read` follows, down to that of
// `head`, can be out of order: they share the ranks they have.
void Ranks::place(size_t head, size_t read)
{
    const size_t low = rank_[head], high = rank_[read];
    std::unordered_map<size_t, size_t> from{{head, head}};      // what follows head: by which it was found
    std::vector<size_t> after{head}, before{read};
    for (size_t i = 0; i < after.size() && !from.contains(read); i++) {
        for (const auto& [next, n]: read_by_[after[i]]) {
            if (rank_[next] <= high && from.emplace(next, after[i]).second) {
                after.push_back(next);
            }
        }
    }
    looked_at_ += after.size();
    if (from.contains(read)) {
        // read reads .. reads head, which reads `read`.
        std::vector<size_t> c{head};
        for (size_t r = read; r != head; r = from.at(r)) {
            c.push_back(r);
        }
        circle_ = std::move(c);
        return;
    }
    std::unordered_map<size_t, size_t> seen{{read, read}};
    for (size_t i = 0; i < before.size(); i++) {
        for (const auto& [next, n]: reads_[before[i]]) {
            if (rank_[next] > low && seen.emplace(next, next).second) {
                before.push_back(next);
            }
        }
    }
    looked_at_ += before.size();
    const auto by_rank = [&](size_t a, size_t b) { return rank_[a] < rank_[b]; };
    std::ranges::sort(after, by_rank);
    std::ranges::sort(before, by_rank);
    std::vector<size_t> all = before, ranks;
    all.insert(all.end(), after.begin(), after.end());
    for (const size_t r: all) {
        ranks.push_back(rank_[r]);
    }
    std::ranges::sort(ranks);
    for (size_t i = 0; i < all.size(); i++) {
        if (rank_[all[i]] != ranks[i]) {
            moved_.emplace_back(all[i], rank_[all[i]]);
            rank_[all[i]] = ranks[i];
        }
    }
}

}
