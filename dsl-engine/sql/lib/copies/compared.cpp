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


#include "compared.hpp"

#include <algorithm>
#include <format>

namespace memoria::sql::copies_impl {

namespace {

constexpr uint8_t Kind = 4;             // the others are of Bounds and FreshReads
constexpr size_t Fixed = 2 + 4 + 8 * 4, Each = 16;
constexpr unsigned Times = 720;         // an hour, if nobody has changed Turn::again

void put(std::vector<uint8_t>& out, uint64_t v, int n) { for (int i = 0; i < n; i++) out.push_back(uint8_t(v >> 8 * i)); }
uint64_t get(const std::vector<uint8_t>& b, size_t at, int n)
{
    uint64_t r = 0;
    for (int i = 0; i < n; i++) r |= uint64_t(b[at + size_t(i)]) << 8 * i;
    return r;
}

bool one_place(const Summed& a, const Summed& b) noexcept { return a.number == b.number && a.term == b.term; }

std::string these(const std::set<uint64_t>& ids)
{
    std::string r = ids.size() == 1 ? "server" : "servers";
    size_t n = 0;
    for (const uint64_t id: ids) r += std::format("{}{}", n++ == 0 ? " " : n == ids.size() ? " and " : ", ", id);
    return r;
}

}

std::vector<uint8_t> Compared::bytes(const Note& n)
{
    std::vector<uint8_t> r{Kind, n.answer};
    put(r, n.oid, 4);
    for (const uint64_t x: {n.sums.number, n.sums.term, uint64_t(n.sums.at), n.sums.total}) put(r, x, 8);
    if (n.sums.all.size() <= MostTold) for (const auto& [container, sum]: n.sums.all) put(r, container, 8), put(r, sum, 8);
    return r;
}

std::optional<Compared::Note> Compared::note(const std::vector<uint8_t>& b)
{
    if (b.size() < Fixed || b[0] != Kind || b[1] > 1 || (b.size() - Fixed) % Each) return std::nullopt;
    Note r{b[1] == 1, uint32_t(get(b, 2, 4)), {get(b, 6, 8), get(b, 14, 8), int64_t(get(b, 22, 8)), get(b, 30, 8), {}}};
    for (size_t at = Fixed; at < b.size(); at += Each) r.sums.all.emplace_hint(r.sums.all.end(), get(b, at, 8), get(b, at + 8, 8));
    return r;
}

bool Compared::heard(uint64_t from, const std::vector<uint8_t>& b)
{
    auto n = note(b);
    if (!n) return false;
    const std::lock_guard guard(lock_);
    if (came_.size() < 1000) came_.emplace_back(from, std::move(*n));       // else it is told again
    return true;
}

void Compared::turn(const Turn& t)
{
    std::vector<std::pair<uint64_t, Note>> came;
    {
        const std::lock_guard guard(lock_);
        came = std::exchange(came_, {});
    }
    for (auto& [oid, d]: t.databases) {
        std::optional<Summed> now;
        {
            const std::lock_guard guard(d.to->lock);
            now = std::exchange(d.to->summed, std::nullopt);
        }
        if (now) mine_[oid] = {.to = d.to, .sums = std::move(*now)};
    }
    // A copy that took the place of another one has not been added up.
    std::erase_if(mine_, [&](const auto& x) {
        const auto d = t.databases.find(x.first);
        if (d != t.databases.end() && d->second.to == x.second.to) return false;
        results_.erase(x.first);
        return true;
    });
    for (auto& [from, n]: came) {
        if (!t.servers.contains(from) || from == t.self || !t.databases.contains(n.oid)) continue;
        Summed& last = theirs_[n.oid][from];
        const bool again = one_place(last, n.sums);
        const auto m = mine_.find(n.oid);
        const bool same_place = m != mine_.end() && one_place(m->second.sums, n.sums);
        // It lacks somebody's, maybe this one's.
        if (again && !n.answer && same_place && t.links) t.links->tell(from, 0, bytes({true, n.oid, m->second.sums}));
        if (again || n.sums.number < last.number) continue;
        last = std::move(n.sums);
        if (same_place) m->second.looks = true;
    }
    std::erase_if(theirs_, [&](const auto& x) { return !t.databases.contains(x.first); });
    const auto now = Clock::now();
    for (auto& [oid, m]: mine_) {
        if (m.looks) look(t, oid, m);
        if (now < m.next || m.times >= Times || (m.whole && m.times) || !t.links) continue;
        m.next = now + t.again;
        m.times++;
        const auto b = bytes({false, oid, m.sums});
        for (const uint64_t to: t.servers) if (to != t.self) t.links->tell(to, 0, b);
    }
}

void Compared::look(const Turn& t, uint32_t oid, Mine& m)
{
    m.looks = false;
    std::map<uint64_t, std::set<uint64_t>> by;          // who has each total
    size_t votes = 0;
    const auto& theirs = theirs_[oid];
    for (const uint64_t id: t.voters) {
        const auto it = theirs.find(id);
        const Summed* const s = id == t.self ? &m.sums : it != theirs.end() && one_place(it->second, m.sums) ? &it->second : nullptr;
        if (!s) continue;
        by[s->total].insert(id);
        votes++;
    }
    m.whole = votes == t.voters.size();
    Copies::Compared& r = results_[oid] = {.number = m.sums.number, .at = m.sums.at};
    if (by.empty()) return;
    const auto most = std::ranges::max_element(by, {}, [](const auto& x) { return x.second.size(); });
    r.enough = most->second.size() * 2 > t.voters.size();
    for (const auto& [total, ids]: by) {
        for (const uint64_t id: ids) (total == m.sums.total ? r.same : r.others).push_back(id);
    }
    if (!r.enough) {
        if (!m.whole || m.others) return;
        m.others = r.others.size();
        return t.say(std::format("{} is not the same on all servers after transaction {}, and no more than half have one: that of {} is as the one here", t.called(oid), m.sums.number,
                                 these({r.same.begin(), r.same.end()})));
    }
    r.differs = most->first != m.sums.total;
    if (!r.differs) {
        if (r.others.size() <= m.others) return;
        m.others = r.others.size();
        return t.say(std::format("the copy of {} on {} is not as that of {} after transaction {}", t.called(oid), these({r.others.begin(), r.others.end()}), these(most->second),
                                 m.sums.number));
    }
    if (m.told) return;
    Event e{.kind = Event::Kind::DIFFERS, .number = m.sums.number, .text = these(most->second)};
    const uint64_t one = *most->second.begin();
    const auto& all = theirs.at(one).all;
    if (!all.empty() && m.sums.all.size() <= MostTold) {
        for (const auto& [container, sum]: all) {
            const auto it = m.sums.all.find(container);
            if (it == m.sums.all.end() || it->second != sum) e.containers.push_back(container);
        }
        for (const auto& [container, sum]: m.sums.all) if (!all.contains(container)) e.containers.push_back(container);
    }
    m.told = m.to->give(std::move(e));
    m.looks = !m.told;                  // it had no room
}

}
