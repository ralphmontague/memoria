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

#include <compare>
#include <cstdint>

namespace memoria {

// Where a commit is in an order that is the user's: a replicated database's
// term and number (docs/msqld-copies-design.md, 2). The store keeps it.
struct SWMRPlace {
    uint64_t term{};
    uint64_t number{};
    bool operator==(const SWMRPlace&) const noexcept = default;
    auto operator<=>(const SWMRPlace&) const noexcept = default;
};

}
