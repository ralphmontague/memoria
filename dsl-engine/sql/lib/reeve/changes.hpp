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

// Which rows a run changed (docs/reeve-design.md, 11.3): told of each by the storage, it gives
// what is left of them in the end.

#include "../storage/keeper.hpp"

#include <map>
#include <string>
#include <vector>

namespace memoria::sql::reeve {

class Changes final: public ChangeListener {
public:
    void changed(const Storage& st, const Table& t, const Row* old, int64_t rid, const Row* row, int64_t now) override;
    size_t mark() const noexcept override;
    void back(size_t mark) noexcept override;
    void finish(bool committed) noexcept override;
    bool empty() const noexcept { return events_.empty(); }
    // What is not yet committed is not kept: an error's.
    void only_committed() noexcept { events_.resize(settled_); }
    // [{table, inserted, updated, deleted, rows: [{was, now}], more}], JSON.
    std::string json() const;

private:
    static constexpr size_t MostRead = 10000, MostShown = 50;
    struct Event {
        uint64_t table{};
        char kind{};                  // i, u, d
        size_t many{};                // 0: one row, told below; else only counted
        int64_t from{}, to{};
        std::string was, now;         // JSON
    };
    std::vector<Event> events_;
    std::map<uint64_t, std::string> names_;
    size_t settled_{};
    mutable bool shut_{};             // a savepoint after the last event: it takes no more
};

}
