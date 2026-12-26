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

#include "levels.hpp"

#include <algorithm>

namespace memoria::circuit {

namespace {

using ee::Kind;

// The places of the token's values as the steps go by: old ones to new ones.
class Moves {
public:
    // The step's columns and registers for the token it now gets. `gone`: its last fresh value
    // was a level and is no more; `more`: it has one more now, a level.
    void step(Pattern& p, bool more, bool gone)
    {
        const auto w = uint32_t(p.width), v = uint32_t(p.values());
        const uint32_t to_w = width_, fresh = uint32_t(p.fresh) + more - gone, to_v = to_w + fresh;
        const auto value = [&](uint32_t i) { return i < w ? place_[i] : to_w + (i - w); };
        const auto reg = [&](uint32_t r) { return r == 0 ? 0 : r <= v ? 1 + value(r - 1) : r - v + to_v; };
        for (auto& c: p.columns) {
            if (c.kind == Column::key || (c.kind == Column::fresh && p.kind != Pattern::head)) {
                c.at = value(c.at);
            }
        }
        for (auto& c: p.code) {
            std::ranges::transform(c.args, c.args.begin(), reg);
        }
        if (p.keep) {
            p.keep = reg(*p.keep);
        }
        std::ranges::transform(p.computed, p.computed.begin(), reg);
        p.width = to_w;
        p.fresh = fresh;
        // The values that go on.
        if (p.kind == Pattern::head) {
            return;
        }
        place_.resize(v + p.computed.size());
        for (uint32_t i = w; i < v; i++) {
            place_[i] = value(i);
        }
        for (uint32_t i = 0; i < p.computed.size(); i++) {
            place_[v + i] = to_v + i;
        }
        width_ = to_v + uint32_t(p.computed.size());
    }

private:
    std::vector<uint32_t> place_;
    uint32_t width_{};
};

}

std::vector<PlanStep> with_levels(std::vector<PlanStep> steps, const std::function<std::optional<size_t>(size_t)>& level_of)
{
    Moves moves;
    std::vector<uint32_t> levels;               // the values that are
    for (auto& s: steps) {
        Pattern& p = s.pattern;
        const bool last = &s == &steps.back();
        const auto to = p.kind == Pattern::match || last ? level_of(p.relation) : std::nullopt;
        moves.step(p, to && !last, false);
        if (!to) {
            continue;
        }
        p.relation = *to;
        if (!last) {
            const auto at = uint32_t(p.width + p.fresh - 1);
            p.columns.push_back({Column::fresh, at});
            levels.push_back(at);
            continue;
        }
        if (levels.empty()) {
            p.columns.push_back({Column::constant, uint32_t(p.consts)});
            s.consts.insert(s.consts.begin() + ptrdiff_t(p.consts), flow::word_of_int(1));
            p.consts++;
            continue;
        }
        // The 1 is the last of the other constants: the calls' registers move by one.
        const auto first_call = uint32_t(1 + p.values() + p.others);
        const auto moved = [&](uint32_t r) { return r >= first_call ? r + 1 : r; };
        for (auto& c: p.code) {
            std::ranges::transform(c.args, c.args.begin(), moved);
        }
        std::ranges::transform(p.computed, p.computed.begin(), moved);
        if (p.keep) {
            p.keep = moved(*p.keep);
        }
        p.others++;
        s.consts.push_back(flow::word_of_int(1));
        const auto call = [&](Fn fn, uint32_t a, uint32_t b) {
            p.code.push_back(Call{fn, Kind::number, {a, b}, {Kind::number, Kind::number}});
            return first_call + uint32_t(p.code.size());
        };
        uint32_t high = 1 + levels[0];
        for (size_t i = 1; i < levels.size(); i++) {
            high = call(Fn::max, high, 1 + levels[i]);
        }
        p.columns.push_back({Column::fresh, uint32_t(p.computed.size())});
        p.computed.push_back(call(Fn::add, high, first_call));
    }
    return steps;
}

std::vector<PlanStep> without_levels(std::vector<PlanStep> steps, const std::function<std::optional<size_t>(size_t)>& without)
{
    Moves moves;
    size_t levels = 0;
    for (auto& s: steps) {
        Pattern& p = s.pattern;
        const bool last = &s == &steps.back();
        const auto to = p.kind == Pattern::match || last ? without(p.relation) : std::nullopt;
        if (to) {
            p.relation = *to;
            p.columns.pop_back();
        }
        if (to && last && levels == 0) {
            p.consts--;
            s.consts.erase(s.consts.begin() + ptrdiff_t(p.consts));
        }
        else if (to && last) {
            p.code.resize(p.code.size() - levels);      // the maxima, one less than the levels, and the sum
            p.computed.pop_back();
            const auto first_call = uint32_t(1 + p.values() + p.others);
            const auto moved = [&](uint32_t r) { return r >= first_call ? r - 1 : r; };
            for (auto& c: p.code) {
                std::ranges::transform(c.args, c.args.begin(), moved);
            }
            std::ranges::transform(p.computed, p.computed.begin(), moved);
            if (p.keep) {
                p.keep = moved(*p.keep);
            }
            p.others--;
            s.consts.pop_back();
        }
        levels += to && !last;
        moves.step(p, false, to && !last);
    }
    return steps;
}

}
