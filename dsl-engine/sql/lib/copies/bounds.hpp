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

// What a server that follows may show: no more than the one that leads has shown (docs/replica-reads-design.md, 4).


#include <memoria/actors/links.hpp>

#include <chrono>
#include <map>
#include <mutex>
#include <set>
#include <vector>

namespace memoria::sql::copies_impl {

class Bounds {
public:
    using Clock = std::chrono::steady_clock;
    // Of each database the last entry that its sessions see, and up to which one the statements on databases are done.
    struct Shown {
        uint64_t statements{};
        std::map<uint32_t, uint64_t> databases;
    };

    // On any thread. False: it is no such note.
    bool heard(const std::vector<uint8_t>& note);
    // The group's thread's, all that follow.
    void take();
    uint64_t of(uint32_t database) const { const auto it = known_.databases.find(database); return it == known_.databases.end() ? 0 : it->second; }
    uint64_t statements() const noexcept { return known_.statements; }

    // Of the server that leads: `now` is what it has shown. `asked`: servers that were told a moment ago what it may have shown, `may`, and wait for that.
    void tell(actors::Links& links, uint64_t self, const std::set<uint64_t>& servers, const Shown& now, const std::vector<uint64_t>& asked, const Shown& may, bool tick);
    // It leads no more, or not yet.
    void nothing_to_tell();
    // When it wants to tell something.
    Clock::time_point soonest() const noexcept { return soonest_; }

private:
    static void merge(Shown& to, const Shown& from);

    std::mutex lock_;
    Shown came_;                            // under the lock
    Shown known_;
    // What the others were told, and what somebody waits for.
    Shown told_, owed_;
    Clock::time_point told_at_{}, soonest_{Clock::time_point::max()};
};

}
