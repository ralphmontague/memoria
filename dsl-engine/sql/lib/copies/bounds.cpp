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

#include "bounds.hpp"

#include <algorithm>

namespace memoria::sql::copies_impl {

namespace {

constexpr uint8_t Kind = 3;             // 1 and 2 are the questions' (fresh.cpp)
constexpr size_t NoteHead = 1 + 8, NoteEach = 4 + 8;
constexpr std::chrono::milliseconds Every{10};

void put(std::vector<uint8_t>& to, uint64_t x, int bytes) { for (int i = 0; i < bytes; i++) to.push_back(uint8_t(x >> 8 * i)); }
uint64_t get(const std::vector<uint8_t>& b, size_t at, int bytes)
{
    uint64_t r = 0;
    for (int i = 0; i < bytes; i++) r |= uint64_t(b[at + size_t(i)]) << 8 * i;
    return r;
}
std::vector<uint8_t> note_of(const Bounds::Shown& s)
{
    std::vector<uint8_t> r{Kind};
    r.reserve(NoteHead + s.databases.size() * NoteEach);
    put(r, s.statements, 8);
    for (const auto& [oid, entry]: s.databases) put(r, oid, 4), put(r, entry, 8);
    return r;
}

}

void Bounds::merge(Shown& to, const Shown& from)
{
    to.statements = std::max(to.statements, from.statements);
    for (const auto& [oid, entry]: from.databases) {
        uint64_t& e = to.databases[oid];
        e = std::max(e, entry);
    }
}

bool Bounds::heard(const std::vector<uint8_t>& b)
{
    if (b.size() < NoteHead || b[0] != Kind || (b.size() - NoteHead) % NoteEach) return false;
    Shown s;
    s.statements = get(b, 1, 8);
    for (size_t at = NoteHead; at < b.size(); at += NoteEach) s.databases[uint32_t(get(b, at, 4))] = get(b, at + 4, 8);
    const std::lock_guard guard(lock_);
    merge(came_, s);
    return true;
}

void Bounds::take()
{
    const std::lock_guard guard(lock_);
    merge(known_, came_);
    came_ = {};
}

void Bounds::tell(actors::Links& links, uint64_t self, const std::set<uint64_t>& servers, const Shown& now, const std::vector<uint64_t>& asked, const Shown& may, bool tick)
{
    const auto at = Clock::now();
    const auto entry_of = [](const Shown& s, uint32_t oid) { const auto it = s.databases.find(oid); return it == s.databases.end() ? 0 : it->second; };
    // What changed; and whether somebody waited for some of it.
    Shown news{now.statements, {}};
    for (const auto& [oid, entry]: now.databases) if (entry > entry_of(told_, oid)) news.databases[oid] = entry;
    const bool any = !news.databases.empty() || now.statements > told_.statements;
    bool waited = owed_.statements && now.statements >= owed_.statements;
    if (waited) owed_.statements = 0;
    waited |= std::erase_if(owed_.databases, [&](const auto& x) { return entry_of(now, x.first) >= x.second; }) != 0;
    if (!asked.empty()) {
        if (may.statements > now.statements) owed_.statements = std::max(owed_.statements, may.statements);
        for (const auto& [oid, entry]: may.databases) if (entry > entry_of(now, oid)) owed_.databases[oid] = std::max(entry_of(owed_, oid), entry);
    }
    soonest_ = Clock::time_point::max();
    if (tick || (any && (waited || at >= told_at_ + Every))) {
        // One that has just asked may have missed what the others were told.
        const auto note = note_of(tick || !asked.empty() ? now : news);
        for (const uint64_t to: servers) if (to != self) links.tell(to, 0, note);
        told_ = now;
        told_at_ = at;
        return;
    }
    if (any) soonest_ = told_at_ + Every;
    if (!asked.empty()) {
        const auto note = note_of(now);
        for (const uint64_t to: asked) links.tell(to, 0, note);
    }
}

void Bounds::nothing_to_tell()
{
    told_ = {};
    owed_ = {};
    soonest_ = Clock::time_point::max();
}

}
