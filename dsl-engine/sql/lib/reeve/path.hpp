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

#include <cstdint>
#include <format>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql::reeve {

// Where a value stands in its document, "order.items[2].sku": a chain of the frames of who walks it,
// made a text only for an error.
struct Path {
    const Path* up{};
    std::string_view name{};
    int64_t item{-1};

    bool empty() const noexcept { return !up; }
    std::string text() const
    {
        std::vector<const Path*> all;
        for (const Path* p = this; p->up; p = p->up) all.push_back(p);
        std::string r;
        for (const Path* p: std::views::reverse(all)) {
            if (r.size() > 300) return r + "..";
            if (p->item >= 0) r += std::format("[{}]", p->item);
            else {
                if (!r.empty()) r += '.';
                size_t n = std::min<size_t>(p->name.size(), 100);
                while (n < p->name.size() && n > 0 && (uint8_t(p->name[n]) & 0xC0) == 0x80) n--;      // whole letters
                r += p->name.substr(0, n);
            }
        }
        return r;
    }
};
inline Path field_path(const Path& path, std::string_view name) noexcept { return {&path, name}; }
inline Path item_path(const Path& path, size_t i) noexcept { return {&path, {}, int64_t(i)}; }

}
