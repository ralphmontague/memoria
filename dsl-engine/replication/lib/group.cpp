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

#include <memoria/replication/group.hpp>

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <exception>
#include <random>

namespace memoria::replication {

namespace {

// Entries read at a time. They are a turn's each, so they are not small.
constexpr uint64_t SOME = 16;

// Ticks. A server that answered no longer ago is there.
constexpr uint64_t HERE = 3;

// And one that said no longer ago that it leads does so.
constexpr uint64_t LED = 20;

// Sizes that are kept in memory; those of older entries are read.
constexpr size_t SIZES = 1 << 16;

}

State Group::first_state(const Settings& settings)
{
    return {0, 0, {0, {settings.joins ? std::vector<ServerID>() : settings.voters.empty() ? std::vector{settings.id} : settings.voters, {}}}};
}

Group::~Group() noexcept
{
    if (proof_) {
        proof_->set(0, 0, 0);
    }
}

Core& Group::core() noexcept
{
    core_->clock(proof_->now());
    return *core_;
}

void Group::prove() noexcept
{
    if (replaced_) {
        proof_->set(0, 0, 0);
    }
    else {
        proof_->set(core_->term(), core_->proved(), core_->leads_until());
    }
}

bool Group::alone() const noexcept
{
    return only_voter() && !core_->tells();         // learners are told, and so is a server that has gone, for a while
}

bool Group::only_voter() const noexcept
{
    const Members& m = core_->members();
    return m.voters.size() == 1 && m.voters.front() == core_->id();
}

bool Group::answers(ServerID server) const noexcept
{
    const auto last = answered_.find(server);
    return server == core_->id() || (last != answered_.end() && ticks_ - last->second <= HERE);
}

Expected<std::unique_ptr<Group>> Group::open(store::BlockDevicePtr device, bool fresh, const State& state, const Settings& settings)
{
    std::unique_ptr<Group> g(new Group());
    g->settings_ = settings;
    LOGOS_TRY(g->log_, Log::open(std::move(device), fresh, {settings.id, state, settings.cache_mb, settings.taken}));
    Opening o = g->log_->opening();
    std::random_device chance;
    o.number = (settings.chance ? settings.chance : uint64_t{chance()} << 32 | chance()) | 1;
    o.seed = o.number;
    // Nobody knows what a server with this number had before.
    o.lost = o.lost || state.members.members.voters.empty();
    // Also of the changes before: one that lost entries asks all that ever had a vote.
    if (settings.alone) o.kept.members = {{o.kept.members.front().index, {{settings.id}, {}}}};
    g->opening_ = o.number;
    g->found_ = {o.end - 1, o.end > o.begin ? o.kept.terms.back().term : o.begin_term};
    g->random_.seed(o.number + 1);
    g->has_ = g->confirmed_ = g->point_ = state.index;
    g->sizes_from_ = o.end;
    g->proof_ = settings.proof ? settings.proof : std::make_shared<Proof>();
    o.now = g->proof_->now();
    Params params;
    params.patience = uint64_t(settings.tick.count()) * params.election_ticks;
    params.fit = [g = g.get()](uint64_t from, uint64_t to) { return g->fit(from, to); };
    g->core_.emplace(std::move(o), std::move(params));
    LOGOS_TRY_VOID(g->work());
    if (!settings.send && g->core_->role() != Role::LEADER) {
        return make_error(ErrorCode::UNSUPPORTED, "server {} is not alone in its group, and can't write to the others", settings.id);
    }
    return g;
}

// The sizes of what is written from `first` on; what was there before goes.
void Group::sized(uint64_t first, const Write& w)
{
    if (first < sizes_from_ || first > sizes_from_ + sizes_.size()) {
        sizes_.clear();
        sizes_from_ = first;
    }
    sizes_.resize(first - sizes_from_);
    for (uint64_t i = 0; i < w.count; i++) {
        sizes_.push_back(w.own == Write::Own::NONE ? static_cast<const Entries*>(w.data.get())->list[w.skip + i].bytes.size() : 0);
    }
    if (sizes_.size() > SIZES) {
        sizes_from_ += sizes_.size() - SIZES;
        sizes_.erase(sizes_.begin(), sizes_.end() - ptrdiff_t(SIZES));
    }
}

uint64_t Group::fit(uint64_t from, uint64_t to)
{
    std::shared_ptr<const Entries> old;
    if (from < sizes_from_) {
        to = std::min({to, sizes_from_, from + SOME});
        auto some = log_->read(from, to);
        if (!some) {                                // the message for it will say so
            return from + 1;
        }
        old = std::move(*some);
    }
    uint64_t bytes = 0, end = from;
    while (end < to) {
        bytes += old ? old->list[end - from].bytes.size() : sizes_[end - sizes_from_];
        if (end > from && bytes > settings_.message_bytes) {
            break;
        }
        end++;
    }
    return end;
}

// Before a write that may take the log's beginning away.
void Group::drop()
{
    uint64_t to = drop_;
    if (to && !alone()) {
        const uint64_t end = core_->end(), last = std::max(end > settings_.keep ? end - settings_.keep : 0, log_->last(settings_.keep_bytes));
        to = std::min({to, last, held()});
    }
    if (to > dropped_) {
        core_->dropped(to);
        dropped_ = to;
    }
}

// All that the core asks for.
Expected<void> Group::work()
{
    while (true)
    {
        Output out = core_->take();
        prove();                        // before the messages: one may tell another server to lead
        confirmed_ = std::max(confirmed_, out.apply);
        if (!out.reads.empty()) {
            there_ = {out.reads.back().ticket, core_->term()};
        }
        // Before the writes: what the core says to others does not need them.
        for (Message& m: out.messages) {
            if (m.kind == Message::Kind::ENTRIES && m.count) {
                auto data = log_->read(m.index + 1, m.index + m.count + 1, out.writes);
                if (!data) {
                    // As if it were lost on its way. Another server may have these entries when it leads.
                    std::fprintf(stderr, "replication: server %" PRIu64 " can't read the entries from %" PRIu64 " on for another one: %s\n",
                                 core_->id(), m.index + 1, std::string(data.error().message()).c_str());
                    continue;
                }
                m.data = std::move(*data);
            }
            if (settings_.send) {
                settings_.send(std::move(m));
            }
        }
        for (const ServerID to: out.states) {
            if (const auto it = giving_.find(to); it == giving_.end() || it->second.there) {     // else it asked for one itself
                give_state(to);
            }
        }
        if (out.writes.empty()) {
            return {};
        }
        for (const Write& w: out.writes) {
            if (w.restart) {
                return make_error(ErrorCode::UNSUPPORTED, "a state came for the server {}, and nobody takes it", core_->id());
            }
            if (w.cut_from || w.count) {
                sized(w.count ? w.first : w.cut_from, w);
            }
        }
        LOGOS_TRY_VOID(log_->perform(out.writes, dropped_));    // after an error it refuses all that follows
        core_->written(out.writes.back().number);
        // A core that counts on entries that are gone would promise them to others.
        if (core_->begin() != log_->begin()) {
            std::fprintf(stderr, "replication: the log begins with entry %" PRIu64 ", its core has %" PRIu64 "\n", log_->begin(), core_->begin());
            std::terminate();
        }
    }
}

Expected<void> Group::hear(const Message& message)
{
    if (replaced_) {
        return {};
    }
    if (message.kind == Message::Kind::ENTRIES_ANSWER) {
        answered_[message.from] = ticks_;
    }
    if (settings_.begins) {
        return hear_with_nothing(message);
    }
    if (message.kind == Message::Kind::PIECE) {
        return piece_came(message);
    }
    if (message.kind == Message::Kind::PIECE_ANSWER) {
        piece_answered(message);
        return work();
    }
    if (message.kind == Message::Kind::ENTRIES_ANSWER && message.yes) {
        if (const auto it = giving_.find(message.from); it != giving_.end() && it->second.there) {
            it->second.has = std::max(it->second.has, message.index);
            it->second.silent = 0;
        }
    }
    if (message.kind == Message::Kind::ENTRIES && message.count) {
        drop();
    }
    LOGOS_TRY_VOID(core().step(message));
    return work();
}

// Its core hears nothing, so it answers by itself: as a server without entries, which could not lead. That makes the leader offer a state.
Expected<void> Group::hear_with_nothing(const Message& message)
{
    using Kind = Message::Kind;
    const bool asks = message.kind == Kind::VOTE || message.kind == Kind::PRE_VOTE, tells = message.kind == Kind::ENTRIES || message.kind == Kind::PIECE;
    // Only who has a vote is asked for it.
    if (!had_vote_ && (asks || (tells && message.yes))) {
        had_vote_ = message.from;
    }
    if (had_vote_ || !tells) {
        return {};
    }
    if (message.kind == Kind::PIECE) {
        return piece_came(message);
    }
    told_by_ = message.from;
    told_at_ = ticks_;
    Message m;
    m.kind = Kind::ENTRIES_ANSWER;
    m.from = core_->id();
    m.to = message.from;
    m.term = message.term;
    m.index = message.index;
    m.opening = opening_;
    settings_.send(std::move(m));
    return {};
}

Expected<void> Group::tick()
{
    if (replaced_) {
        return {};
    }
    ticks_++;
    if (settings_.begins) {
        if (had_vote_ || ticks_ - told_at_ > LED) {
            told_by_ = 0;
        }
        tick_states();
        return {};
    }
    tick_states();
    core().tick();
    return work();
}

bool Group::leads() const noexcept
{
    return core_->role() == Role::LEADER && core_->term_of(confirmed_) == core_->term();
}

Expected<const Entries::One*> Group::at(uint64_t index)
{
    if (!read_ || index < read_from_ || index - read_from_ >= read_->list.size()) {
        LOGOS_TRY(read_, log_->read(index, std::min(index + SOME, confirmed_ + 1)));
        read_from_ = index;
    }
    return &read_->list[index - read_from_];
}

// `index`: of the last one had; then of the one given.
Expected<std::optional<Group::Entry>> Group::after(uint64_t& index)
{
    while (index < confirmed_) {
        LOGOS_TRY(const Entries::One* const e, at(index + 1));
        index++;
        if (e->kind < KIND_MEMBERS) {
            return Entry{index, e->kind, e->bytes};
        }
    }
    return std::nullopt;
}

Expected<std::optional<Group::Entry>> Group::entry(uint64_t index)
{
    if (index < log_->begin() || index > confirmed_) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "entry {} is asked for, there are those from {} on, confirmed up to {}", index, log_->begin(), confirmed_);
    }
    LOGOS_TRY(const Entries::One* const e, at(index));
    return e->kind < KIND_MEMBERS ? std::optional(Entry{index, e->kind, e->bytes}) : std::nullopt;
}

Expected<std::optional<Group::Entry>> Group::next() { return after(has_); }

Expected<std::optional<Group::Entry>> Group::peek()
{
    uint64_t index = has_;
    return after(index);
}

Expected<std::optional<Group::Entry>> Group::ahead()
{
    for (uint64_t index = has_ + 1; index < log_->end(); index++) {
        LOGOS_TRY(ahead_, log_->read(index, index + 1));        // not read_: another entry may take its place yet
        if (const Entries::One& e = ahead_->list[0]; e.kind < KIND_MEMBERS) {
            return Entry{index, e.kind, e.bytes};
        }
    }
    return std::nullopt;
}

Expected<Group::Proposed> Group::propose(uint8_t kind, std::span<const uint8_t> bytes)
{
    if (kind >= KIND_MEMBERS) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "entries of the kind {} are the group's own", kind);
    }
    if (!leads()) {
        return make_error(ErrorCode::REFUSED, "server {} does not lead the group, {} does", core_->id(), core_->leader());
    }
    if (has_ < confirmed_) {
        LOGOS_TRY(const auto left, peek());
        if (left) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "the state has the entries up to {}, and there are some up to {}", has_, confirmed_);
        }
    }
    auto data = std::make_shared<Entries>();
    if (alone()) {
        data->list.push_back({bytes, 0, kind, 0});      // the write ends before this returns
    }
    else {
        data->owned.assign(bytes.begin(), bytes.end());
        data->list.push_back({data->owned, 0, kind, 0});
    }
    drop();
    // The core asks for its size at once.
    Write w;
    w.count = 1;
    w.data = data;
    sized(core_->end(), w);
    LOGOS_TRY(const uint64_t index, core().propose(1, std::move(data)));
    const Proposed made{index, core_->term()};
    LOGOS_TRY_VOID(work());
    return made;
}

Expected<void> Group::hand_over(ServerID to)
{
    LOGOS_TRY_VOID(core().hand_over(to));
    return work();
}

Expected<void> Group::tell(ServerID to)
{
    core().tell(to);
    return work();
}

std::optional<uint64_t> Group::lacks(ServerID server, bool soon)
{
    if (!answers(server) || (soon && !giving_.empty())) {
        return std::nullopt;
    }
    const auto n = core_->lacks(server);
    const uint64_t end = core_->end();
    if (n && *n && soon && fit(end - *n, end) != end) {              // also when the log does not have them any more
        return std::nullopt;
    }
    return n;
}

Expected<void> Group::change(Change what, ServerID server)
{
    Members after = members();
    if (what == Change::REMOVE && server == core_->id()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "server {} leads the group, and is to hand it over before it is removed", server);
    }
    if (what == Change::MAKE_VOTER && !answers(server)) {
        return make_error(ErrorCode::CONFLICT, "server {} does not answer", server);
    }
    if (what == Change::MAKE_VOTER || after.votes(server)) {
        std::erase(after.voters, server);
        if (what == Change::MAKE_VOTER) {
            after.voters.push_back(server);
        }
        const auto here = size_t(std::ranges::count_if(after.voters, [&](ServerID id) { return answers(id); }));
        if (here < after.majority()) {
            return make_error(ErrorCode::CONFLICT, "of the {} servers that would vote then, {} answer", after.voters.size(), here);
        }
    }
    LOGOS_TRY_VOID(core().change(what, server));
    if (what == Change::REMOVE) {
        giving_.erase(server);
    }
    return work();
}

Expected<Group::Round> Group::ask_round()
{
    if (!leads()) {
        return make_error(ErrorCode::REFUSED, "server {} does not lead the group, {} does", core_->id(), core_->leader());
    }
    LOGOS_TRY(const uint64_t number, core().read());
    const Round round{number, core_->term()};
    LOGOS_TRY_VOID(work());
    return round;
}

// Terms never go down along a log, so nothing of an older one comes after a confirmed entry of a later one.
Group::Fate Group::fate(const Proposed& entry) const noexcept
{
    const uint64_t term = confirmed_ + 1 >= core_->begin() ? core_->term_of(confirmed_) : 0;
    if (confirmed_ < entry.index) {
        return term > entry.term ? Fate::GONE : Fate::OPEN;
    }
    return entry.index >= core_->begin() && core_->term_of(entry.index) == entry.term ? Fate::THERE : Fate::GONE;
}

void Group::has(const Proposed& entry) noexcept { has_ = std::max(has_, entry.index); }

Expected<uint64_t> Group::add(uint8_t kind, std::span<const uint8_t> bytes)
{
    LOGOS_TRY(const Proposed made, propose(kind, bytes));
    if (fate(made) != Fate::THERE) {
        return make_error(ErrorCode::CONFLICT, "entry {} was written, and is not confirmed", made.index);
    }
    has(made);
    return made.index;
}

State Group::state() const
{
    auto s = core_->state_at(has_);
    return s ? std::move(*s) : State{};             // it is between the log's beginning and what is applied
}

void Group::point(const State& state) noexcept
{
    if (state.index > point_) {
        if (point_ + 1 > log_->begin()) {
            drop_ = point_ + 1;
        }
        point_ = state.index;
    }
}

}
