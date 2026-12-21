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

namespace memoria::sql {

// G15: a column type's COLLATE clause as SQL (empty: the type's own).
std::string collate_sql(SqlType t)
{
    if (!t.coll || t.coll == CollIndeterminate || !collatable(t)) return {};
    return " COLLATE " + collation_shown(t.coll);
}
namespace session_impl {

// PostgreSQL's makeObjectName: name1_name2_label within NAMEDATALEN - 1
// bytes, the longer of the names cut first, at a character's start (Q-R37:
// generated names past 63 bytes could not be typed: identifiers are cut).
std::string object_name(std::string_view name1, std::string_view name2, std::string_view label)
{
    size_t overhead = (name2.empty() ? 0 : 1) + (label.empty() ? 0 : label.size() + 1);
    const size_t avail = overhead < 63 ? 63 - overhead : 0;
    size_t n1 = name1.size(), n2 = name2.size();
    while (n1 + n2 > avail) {
        if (n1 > n2) n1--;
        else n2--;
    }
    auto clip = [](std::string_view s, size_t n) {
        while (n > 0 && n < s.size() && (uint8_t(s[n]) & 0xC0) == 0x80) n--;
        return s.substr(0, n);
    };
    std::string r(clip(name1, n1));
    if (!name2.empty()) r += "_" + std::string(clip(name2, n2));
    if (!label.empty()) r += "_" + std::string(label);
    return r;
}

// The rows of the tables a plan scans, as their row ids estimate them (a
// read by an index few: none counted).
int64_t scanned(const Plan& p)
{
    if (p.count_rows) return 0;   // count(*) of a table: its size, no row read
    int64_t n = p.kind == PK::scan && p.table && !p.index ? p.table->size_hint - 1 : 0;
    if (p.in) n += scanned(*p.in);
    if (p.in2) n += scanned(*p.in2);
    return n;
}
}   // namespace session_impl

}   // namespace memoria::sql

