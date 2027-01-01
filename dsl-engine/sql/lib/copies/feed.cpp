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

#include "copies_impl.hpp"

#include <algorithm>

namespace memoria::sql::copies_impl {

void Feed::has(const SWMRPlace& shown, const SWMRPlace& there)
{
    on_disk = there;
    seen = std::max({seen, shown.number, there.number});
    if (const auto next = after_number(seen); next != past.begin()) {
        if (const Transaction& t = *std::prev(next); t.whole) some_of = std::max(some_of, t.end);
    }
    while (!past.empty() && past.front().number <= on_disk.number) past.pop_front();
}

std::string Feed::look()
{
    bool again;
    std::string resigns;
    std::optional<SWMRPlace> shown, there;
    {
        const std::lock_guard guard(to->lock);
        again = std::exchange(to->again, false);
        resigns = std::exchange(to->resigns, {});
        there = std::exchange(to->on_disk, std::nullopt);
        shown = std::exchange(to->shown, std::nullopt);
        if (stopped.empty()) stopped = to->stopped;
        if (damaged != to->damaged) damaged = to->damaged;
    }
    if (again) {
        cursor = needs();
        past.clear();
        led = 0;
    }
    if (there) has(shown.value_or(*there), *there);
    return resigns;
}

uint64_t Feed::may_show(uint64_t confirmed) const
{
    const std::lock_guard guard(to->lock);
    if (!led || to->shows_in != led) return confirmed;
    uint64_t r = std::max(shown(), some_of);
    for (auto t = after_number(to->shows); t != past.begin();) {
        if ((--t)->whole) return std::max(r, t->end);
    }
    return r;
}

void Feed::lose()
{
    (void)to->give({.kind = Event::Kind::LOST});
    led = 0;
    // The next leader may have all of the transaction that is not finished.
    if (!past.empty() && !past.back().whole) cursor = past.back().entry - 1;
}

bool Feed::give_entry(uint32_t oid, uint64_t index, const Confirmed::Entry& entry)
{
    const Heads& heads = entry.heads;
    // While it is led here all entries are of its own.
    if (!led && !to->room()) return false;
    for (const Head& h: heads.parts) {
        if (h.database != oid) continue;
        if (!led) {
            const auto part = entry.bytes.subspan(h.from, h.size);
            if (!to->give({.kind = Event::Kind::PIECE, .piece = {{heads.term, h.number}, h.flags, {part.begin(), part.end()}}})) return false;
        }
        else if (h.flags & Piece::LAST) (void)to->give({.kind = Event::Kind::AGREED, .number = h.number});
    }
    for (const Head& h: heads.parts) {
        if (h.database != oid) continue;
        if (h.number <= seen) some_of = std::max(some_of, index);
        if (h.number <= on_disk.number) continue;
        const bool open = !past.empty() && !past.back().whole;
        if (h.flags & (Piece::FIRST | Piece::GONE) && open) past.pop_back();
        if (h.flags & Piece::FIRST) past.push_back({h.number, index, false});
        if (h.flags & Piece::LAST && !past.empty()) past.back().whole = true, past.back().end = index;
    }
    return true;
}

Expected<void> Feed::give(uint32_t oid, Confirmed& log, uint64_t most)
{
    for (;;) {
        while (cursor < std::min(log.last(), most)) {
            LOGOS_TRY(const auto e, log.entry(cursor + 1, !led));
            if (e) {
                if (led && e->heads.term != led) {
                    lose();
                    continue;
                }
                // The next entries may be of a database that the statement makes, or need what it was made of as it was.
                if (e->statement && !led && cursor + 1 > log.done()) return {};
                if (!give_entry(oid, cursor + 1, *e)) return {};
            }
            cursor++;
        }
        if (!led || log.led() == led) break;
        lose();
    }
    if (!led) {
        if (const uint64_t term = log.term_at(cursor); term > reached && to->give({.kind = Event::Kind::REACHED, .number = term})) reached = term;
        if (const uint64_t term = log.led(); term && log.last() >= after && to->give({.kind = Event::Kind::LEAD, .number = term})) led = term;
    }
    return {};
}

// ----

std::vector<std::pair<uint32_t, Piece>> waiting(std::map<uint32_t, Feed>& databases, uint32_t& next, uint64_t term, size_t most)
{
    std::vector<std::pair<uint32_t, Piece>> r;
    size_t bytes = 0;
    auto it = databases.lower_bound(next);
    for (size_t n = databases.size(); n && bytes < most; n--, ++it) {
        if (it == databases.end()) it = databases.begin();
        Feed& d = it->second;
        const std::lock_guard guard(d.to->lock);
        while (!d.to->pieces.empty() && bytes < most) {
            Piece& p = d.to->pieces.front();
            Feed* other = nullptr;
            if (p.with) {
                if (const auto o = databases.find(p.with->database); o != databases.end() && o->second.led == term) other = &o->second;
                if (other) {
                    // Its transaction has the writer till both are confirmed, so what is there comes before.
                    const std::lock_guard theirs(other->to->lock);
                    if (!other->to->pieces.empty()) break;
                }
            }
            const size_t size = p.bytes.size() + sizeof(Piece);
            d.to->piece_bytes -= size;
            // Both or none.
            if (p.place.term == term && d.led == term && (!p.with || (other && p.with->piece.place.term == term))) {
                bytes += size;
                if (p.with) {
                    bytes += p.with->piece.bytes.size() + sizeof(Piece);
                    r.emplace_back(p.with->database, std::move(p.with->piece));
                }
                r.emplace_back(it->first, std::move(p));
            }
            d.to->pieces.pop_front();
        }
    }
    if (!r.empty()) next = r.back().first + 1;
    return r;
}

}
