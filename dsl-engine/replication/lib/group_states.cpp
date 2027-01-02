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

// A state for another server, in pieces (docs/shard-copies-design.md, "SC-d in detail").

#include <memoria/replication/group.hpp>

#include <cinttypes>
#include <cstdio>

namespace memoria::replication {

namespace {

constexpr size_t PIECES = 8;                // under way to one server
constexpr unsigned AGAIN = 10, SILENT = 100;            // ticks

}

// ---- The one that gives

// The entries from here on stay.
uint64_t Group::held() const noexcept
{
    uint64_t from = ~uint64_t{0};
    for (const auto& [to, g]: giving_) {
        from = std::min(from, std::max(g.state.index, g.has) + 1);
    }
    if (settings_.states) from = std::min(from, settings_.states->needs().value_or(from));
    // A server that wants a state goes on with the entries meanwhile, and needs those after the state when it has come.
    if (taking_.number && taking_.since <= SILENT) from = std::min(from, taking_.index + 1);
    return from;
}

// It is tried again with each heartbeat, and said once.
void Group::say(ServerID to, const std::string& why)
{
    if (std::exchange(said_, why) != why) {
        std::fprintf(stderr, "replication: server %" PRIu64 " can't give its state to the server %" PRIu64 ": %s\n", core_->id(), to, why.c_str());
    }
}

// `least`: an older one is of no use there. None is given then, and it will ask again.
// Nor to a server that does not answer. Its shard may be about to open, with all that was sent meanwhile before it: it would take a state that is
// forgotten here, and lack entries once more.
void Group::give_state(ServerID to, uint64_t least, std::optional<std::span<const uint8_t>> has)
{
    giving_.erase(to);
    const auto last = answered_.find(to);
    if (!settings_.states || wants_ || last == answered_.end() || ticks_ - last->second > AGAIN) {
        core_->state_sent(to, {});
        return;
    }
    const bool parts = settings_.states->in_parts();
    if (parts && !has) {
        // It is to ask.
        Message m;
        m.kind = Message::Kind::PIECE;
        m.from = core_->id();
        m.to = to;
        m.term = core_->term();
        m.index = core_->begin() - 1;
        m.yes = members().votes(to);
        settings_.send(std::move(m));
        core_->state_sent(to, {});
        return;
    }
    auto copy = parts ? settings_.states->copy_for(to, *has) : settings_.states->copy();
    if (copy && !*copy) {
        core_->state_sent(to, {});
        return;
    }
    if (!copy || (*copy)->state.index + 1 < core_->begin()) {
        say(to, copy ? "it is older than the log" : std::string(copy.error().message()));
        core_->state_sent(to, {});
        return;
    }
    if ((*copy)->state.index < least) {
        return;
    }
    Giving& g = giving_[to];
    g.number = random_() | 1;
    g.copy = std::move(*copy);
    g.state = g.copy->state;
    give_pieces(to);
}

void Group::give_pieces(ServerID to)
{
    Giving& g = giving_.at(to);
    while (g.copy && g.sent.size() < PIECES) {
        auto bytes = g.copy->next(settings_.message_bytes);
        if (!bytes) {
            say(to, std::string(bytes.error().message()));
            forget_state(to);
            return;
        }
        Message m;
        m.kind = Message::Kind::PIECE;
        m.from = core_->id();
        m.to = to;
        m.term = core_->term();
        m.index = g.state.index;
        m.index_term = g.state.term;
        m.members = {g.state.members};
        m.opening = g.number;
        m.round = g.next;
        m.whole = bytes->empty();
        m.yes = members().votes(to);
        auto data = std::make_shared<Entries>();
        data->owned = std::move(*bytes);
        data->list.push_back({data->owned, 0, 0, 0});
        m.data = std::move(data);
        if (m.whole) {
            g.copy.reset();
        }
        settings_.send(g.sent.emplace(g.next++, std::move(m)).first->second);
    }
}

void Group::forget_state(ServerID to)
{
    giving_.erase(to);
    core_->state_sent(to, {});
}

void Group::piece_answered(const Message& m)
{
    if (core_->role() != Role::LEADER || !members().has(m.from)) {
        return;
    }
    const auto it = giving_.find(m.from);
    Giving* const had = it == giving_.end() ? nullptr : &it->second;
    const bool again = had && had->opening && had->opening != m.last;       // it was opened since it said something, and has nothing of what was sent
    if (!m.yes && (!had ? !m.opening : again)) {
        const auto* const data = static_cast<const Entries*>(m.data.get());
        give_state(m.from, m.index, data && data->list.size() == 1 ? std::optional(data->list[0].bytes) : std::nullopt);
        return;
    }
    if (!had || m.opening != had->number) {
        return;
    }
    Giving& g = *had;
    g.opening = m.last;
    if (m.yes) {
        g.silent = 0;
        // The next heartbeat's answer says what it has.
        g.there = true;
        said_.clear();
        g.copy.reset();
        g.sent.clear();
        core_->state_sent(m.from, g.state.index);
        return;
    }
    if (const auto more = g.sent.upper_bound(m.round); more != g.sent.begin()) {
        g.silent = 0;
        g.sent.erase(g.sent.begin(), more);
        give_pieces(m.from);
    }
}

// ---- The one that takes

void Group::want_state(bool ask) noexcept
{
    if (!wants_) {
        wants_ = true;
        core().yield();
        prove();
        taking_.silent = AGAIN;
    }
    asks_ = ask;
}

void Group::answer_piece(ServerID to, uint64_t copy, uint64_t had, bool all)
{
    Message m;
    m.kind = Message::Kind::PIECE_ANSWER;
    m.from = core_->id();
    m.to = to;
    m.term = core_->term();
    m.opening = copy;
    m.index = begins() - 1;                  // without these entries a state is of no use here
    m.round = had;
    m.last = opening_;
    m.yes = all;
    if (!copy && !all && settings_.states && settings_.states->in_parts()) {
        auto data = std::make_shared<Entries>();
        data->owned = settings_.states->has();
        data->list.push_back({data->owned, 0, 0, 0});
        m.data = std::move(data);
    }
    settings_.send(std::move(m));
}

Expected<void> Group::piece_came(const Message& m)
{
    const auto* const data = static_cast<const Entries*>(m.data.get());
    if (m.opening && m.opening == refused_) {
        return {};
    }
    if (!m.opening) {
        // That server has a state, which is given to who asks.
        if (m.index > confirmed_) lacks_at_ = ticks_;
        if (settings_.states && (wants_ ? asks_ : m.index > confirmed_) && taking_.silent >= AGAIN) {
            taking_.silent = 0;
            if (settings_.states->may_ask(lacks())) answer_piece(m.from, 0, 0, false);
        }
        return {};
    }
    if (!settings_.states || m.members.size() != 1 || !data || data->list.size() != 1 || (wants_ && !asks_)) {
        return {};
    }
    if (!wants_ && m.index <= confirmed_) {
        answer_piece(m.from, m.opening, m.round, true);         // it has all that
        return {};
    }
    if (m.index + 1 < begins()) {
        if (m.opening == taking_.number) taking_ = {};          // it took too long
        return {};
    }
    if (m.opening != taking_.number) {
        if (m.round != 1) {
            answer_piece(m.from, m.opening, 0, false);
            return {};
        }
        if (m.term < taking_.term) {
            return {};
        }
    }
    LOGOS_TRY(const bool taken, this->taken(m, data->list[0].bytes));
    if (!taken) {
        return {};
    }
    answer_piece(m.from, m.opening, taking_.had, replaced_);
    return {};
}

// It says so again with its heartbeats.
bool Group::lacks() const noexcept { return lacks_at_ && ticks_ - *lacks_at_ <= 2 * AGAIN; }

// False: it can't be taken, and the rest of it is not either.
Expected<bool> Group::taken(const Message& m, std::span<const uint8_t> bytes)
{
    auto r = [&]() -> Expected<void> {
        if (m.opening != taking_.number) {
            LOGOS_TRY_VOID(settings_.states->begin({m.index, m.index_term, m.members[0]}));
            taking_ = {m.opening, 0, m.term, 0, m.index, 0};
        }
        taking_.silent = taking_.since = 0;
        if (m.round != taking_.had + 1) return {};
        if (!bytes.empty()) {
            LOGOS_TRY_VOID(settings_.states->add(bytes));
        }
        taking_.had++;
        if (m.whole) {
            LOGOS_TRY_VOID(settings_.states->end());
            replaced_ = true;
            prove();
        }
        return {};
    }();
    if (r) return true;
    if (!settings_.states->in_parts()) return std::unexpected(std::move(r.error()));
    refused_ = m.opening;
    taking_ = {};
    return false;
}

void Group::tick_states()
{
    taking_.silent++;
    taking_.since++;
    if (wants_ && taking_.silent >= AGAIN && asks_ && leader()) {
        taking_.silent = 0;
        if (settings_.states->may_ask(lacks())) answer_piece(leader(), 0, 0, false);
    }
    if (core_->role() != Role::LEADER) {
        giving_.clear();
        return;
    }
    for (auto it = giving_.begin(); it != giving_.end();) {
        const ServerID to = it->first;
        Giving& g = it->second;
        ++it;
        g.silent++;
        if (g.there) {
            if (g.has >= confirmed_ || g.silent > SILENT) {
                giving_.erase(to);
            }
        }
        else if (g.silent > SILENT) {
            forget_state(to);
        }
        else if (g.silent % AGAIN == 0) {
            for (const auto& [n, m]: g.sent) {
                settings_.send(m);
            }
        }
    }
}

}
