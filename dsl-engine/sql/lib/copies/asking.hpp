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

// How often another server is asked for a database (docs/self-healing-design.md, 5). Of the group's thread.

#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>

namespace memoria::sql::copies_impl {

class Asking {
public:
    using Time = std::chrono::steady_clock::time_point;
    using Pause = std::chrono::milliseconds;
    static constexpr uint32_t Entries = 0;      // instead of a database: no log has the entries any more that this server lacks

    struct Settings {
        Pause first, most;      // the first time at once, then after these
        Pause calm;             // without a copy for so long all begins anew. One that differs after a copy is not asked for before
    };
    struct One {
        unsigned tries{};       // since it was calm
        Time last{};
        std::optional<Time> came;
        uint64_t size{};        // of its file there, as far as it is known
        bool useless{};         // its file here
    };

    // Each that ended, well or not.
    void tried(uint32_t database, bool came, const Settings& s, Time now)
    {
        One& o = all_[database];
        if (o.tries && now - o.last >= s.calm) o.tries = 0;
        o.tries++;
        o.last = now;
        if (came) o.came = now, o.useless = false;
    }
    // When it may be asked for. In the past: now.
    Time next(uint32_t database, bool differs, const Settings& s, Time now) const
    {
        const auto it = all_.find(database);
        if (it == all_.end() || !it->second.tries) return {};
        const One& o = it->second;
        if (now - o.last >= s.calm) return {};
        if (differs && o.came) return *o.came + s.calm;
        return o.last + std::min(Pause(s.first * (1ll << std::min(o.tries - 1, 30u))), s.most);
    }
    One& of(uint32_t database) { return all_[database]; }
    unsigned tries(uint32_t database, const Settings& s, Time now) const
    {
        const auto it = all_.find(database);
        return it == all_.end() || now - it->second.last >= s.calm ? 0 : it->second.tries;
    }

private:
    std::map<uint32_t, One> all_;
};

}
