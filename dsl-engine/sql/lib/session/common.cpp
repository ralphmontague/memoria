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

// The session (docs/sql-architecture-design.md, M1): the session's state: the shared core, the engine, prepared statements.

#include "internal.hpp"

#include <set>

namespace memoria::sql {

namespace session_impl {

// The rows of the tables a plan scans, as their row ids estimate them (a
// read by an index few: none counted).
static int64_t scanned(const Plan& p, std::set<const Plan*>& kept)
{
    if ((p.kind == PK::kept || p.kind == PK::recursion) && !kept.insert(&p).second) return 0;       // for another reader
    if (p.count_rows) return 0;   // count(*) of a table: its size, no row read
    int64_t n = p.kind == PK::scan && p.table && !p.index ? p.table->size_hint - 1 : 0;
    if (p.in) n += scanned(*p.in, kept);
    if (p.in2) n += scanned(*p.in2, kept);
    for (size_t i = 0; i < p.inputs.size(); i++) {
        if (!p.question || p.question->whole[i]) n += scanned(*p.inputs[i], kept);
    }
    return n;
}

int64_t scanned(const Plan& p)
{
    std::set<const Plan*> kept;
    return scanned(p, kept);
}
}   // namespace session_impl

}   // namespace memoria::sql

