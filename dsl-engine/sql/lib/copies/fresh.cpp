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

#include "../types/sql_types.hpp"
#include "fresh.hpp"

#include <algorithm>
#include <cstring>
#include <format>
#include <random>

namespace memoria::sql::copies_impl {

namespace {
constexpr size_t MostNotes = 1024;      // that wait; those after them are lost
constexpr size_t NoteBytes = 1 + 3 * 8, PlaceBytes = 4 + 8;
}

FreshReads::FreshReads()
{
    std::random_device d;
    life_ = uint64_t(d()) << 32 | d();
}

std::vector<uint8_t> FreshReads::bytes(const Note& n)
{
    std::vector<uint8_t> r{uint8_t(n.answer ? 2 : 1)};
    for (const uint64_t x: {n.life, n.question, n.place}) for (int i = 0; i < 8; i++) r.push_back(uint8_t(x >> 8 * i));
    for (const auto& [oid, place]: n.places) {
        for (int i = 0; i < 4; i++) r.push_back(uint8_t(oid >> 8 * i));
        for (int i = 0; i < 8; i++) r.push_back(uint8_t(place >> 8 * i));
    }
    return r;
}

std::optional<FreshReads::Note> FreshReads::note(const std::vector<uint8_t>& b)
{
    if (b.size() < NoteBytes || (b[0] != 1 && b[0] != 2) || (b.size() - NoteBytes) % PlaceBytes) return std::nullopt;
    uint64_t x[3]{};
    for (size_t i = 0; i < 24; i++) x[i / 8] |= uint64_t(b[1 + i]) << i % 8 * 8;
    Note r{b[0] == 2, x[0], x[1], x[2], {}};
    for (size_t at = NoteBytes; at < b.size(); at += PlaceBytes) {
        uint32_t oid = 0;
        uint64_t place = 0;
        for (size_t i = 0; i < 4; i++) oid |= uint32_t(b[at + i]) << i * 8;
        for (size_t i = 0; i < 8; i++) place |= uint64_t(b[at + 4 + i]) << i * 8;
        r.places[oid] = place;
    }
    return r;
}

Expected<bool> FreshReads::wait(Bell& bell, std::vector<uint32_t> of, Clock::time_point until, std::function<bool ()> gives_up)
{
    Waits w{std::move(of), until, std::move(gives_up), {}, {}};
    auto later = w.answer.get_future();
    {
        const std::lock_guard guard(lock_);
        if (ended_) return sql_error("57P01", "the server stops");
        new_.push_back(std::move(w));
    }
    bell.ring();
    StackSuspend suspend;
    return later.get();
}

void FreshReads::heard(uint64_t from, const std::vector<uint8_t>& b)
{
    const auto n = note(b);
    if (!n) return;
    const std::lock_guard guard(lock_);
    if (notes_.size() < MostNotes) notes_.emplace_back(from, *n);
}

std::vector<uint64_t> FreshReads::turn(const Turn& t)
{
    std::vector<std::pair<uint64_t, Note>> notes;
    {
        const std::lock_guard guard(lock_);
        notes.swap(notes_);
        for (Waits& w: new_) {
            soonest_ = std::min(soonest_, w.until);
            next_.push_back(std::move(w));
        }
        new_.clear();
    }
    if (t.leader) alone_.reset();
    else if (!alone_) alone_ = Clock::now();
    for (const auto& [from, n]: notes) {
        if (n.answer) hear_answer(n);
        else hear_question(t, from, n);
    }
    ask(t);
    auto answered = answer(t);
    if (!asked_ && !next_.empty()) ask(t);          // this server leads, and has answered

    std::erase_if(placed_, [&](Waits& w) {
        bool all = true;
        for (size_t i = 0; i < w.of.size(); i++) {
            const uint32_t oid = w.of[i];
            const uint64_t place = w.places[i];
            const auto it = t.databases.find(oid);
            if (it != t.databases.end() && !it->second.stopped.empty()) {
                w.answer.set_error(std::move(sql_error("57P03", std::format("a database stopped on this server: {}", it->second.stopped)).error()));
                return true;
            }
            const bool here = it != t.databases.end() && it->second.to && it->second.to->place >= place;
            if (!here && it != t.databases.end() && it->second.to && it->second.to->wanted < place) it->second.to->wanted = place;
            all &= here;
        }
        if (all) w.answer.set_value(true);
        return all;
    });
    const auto now = Clock::now();
    if (!t.tick && t.leader && now < soonest_) return answered;
    const bool nobody = alone_ && now - *alone_ >= t.patience;
    soonest_ = Clock::time_point::max();
    for (auto* const all: {&next_, &now_, &placed_}) {
        std::erase_if(*all, [&](Waits& w) {
            if (nobody) w.answer.set_error(std::move(sql_error("57P03", "no server leads the group").error()));
            else if (now >= w.until || (w.gives_up && w.gives_up())) w.answer.set_value(false);
            else {
                soonest_ = std::min(soonest_, w.until);
                return false;
            }
            return true;
        });
    }
    return answered;
}

// One question at a time, for all who came before it goes. With each tick it goes once more, to whoever leads now: whoever gets it first or last,
// what the answer says was confirmed after the question had begun.
void FreshReads::ask(const Turn& t)
{
    const bool anew = !asked_ && !next_.empty();
    if (anew) {
        now_ = std::exchange(next_, {});
        number_++;
        asked_ = true;
    }
    if (!asked_ || !(anew || t.tick)) return;
    const Note n{false, life_, number_, 0, {}};
    if (t.leads) hear_question(t, t.self, n);
    else if (t.leader && t.leader != t.self && t.links) t.links->tell(t.leader, 0, bytes(n));
}

void FreshReads::hear_question(const Turn& t, uint64_t from, const Note& n)
{
    Question& q = questions_[from];
    // One that comes late or again has nobody who waits for it any more, or is asked already.
    if (q.life == n.life && q.number >= n.question) return;
    q = {n.life, n.question, t.proof.now()};
}

void FreshReads::hear_answer(const Note& n)
{
    if (!asked_ || n.life != life_ || n.question != number_) return;
    asked_ = false;
    for (Waits& w: now_) {
        for (const uint32_t oid: w.of) {
            const auto it = n.places.find(oid);
            w.places.push_back(it == n.places.end() ? n.place : it->second);
        }
        placed_.push_back(std::move(w));
    }
    now_.clear();
}

// Of the server that leads. Nobody else had confirmed anything when the question was here, and the others show nothing that this one has not shown. So what it
// may have shown by now has all that anybody had seen when it was asked.
std::vector<uint64_t> FreshReads::answer(const Turn& t)
{
    std::vector<uint64_t> answered;
    if (!t.leads) {
        questions_.clear();
        return answered;
    }
    if (questions_.empty()) return answered;
    const Bounds::Shown may = t.may();              // now, and not before the questions were here
    std::erase_if(questions_, [&](const auto& x) {
        const auto& [from, q] = x;
        if (!t.proof.holds(t.term, q.at)) return false;
        const Note n{true, q.life, q.number, t.confirmed, may.databases};
        if (from == t.self) hear_answer(n);
        else if (t.links) {
            t.links->tell(from, 0, bytes(n));
            answered.push_back(from);
        }
        return true;
    });
    return answered;
}

void FreshReads::end()
{
    std::vector<Waits> all;
    {
        const std::lock_guard guard(lock_);
        ended_ = true;
        all.swap(new_);
    }
    for (auto* const x: {&next_, &now_, &placed_}) {
        std::ranges::move(*x, std::back_inserter(all));
        x->clear();
    }
    for (Waits& w: all) w.answer.set_error(std::move(sql_error("57P01", "the server stops").error()));
}

}
