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

}

State Group::first_state(const Settings& settings) { return {0, 0, {0, {{settings.id}, {}}}}; }

Group::~Group() noexcept = default;

Expected<std::unique_ptr<Group>> Group::open(store::BlockDevicePtr device, bool fresh, const State& state, const Settings& settings)
{
    std::unique_ptr<Group> g(new Group());
    LOGOS_TRY(g->log_, Log::open(std::move(device), fresh, {settings.id, state, settings.cache_mb}));
    Opening o = g->log_->opening();
    std::random_device chance;
    o.number = uint64_t{chance()} << 32 | chance() | 1;
    o.seed = o.number;
    g->has_ = g->confirmed_ = g->point_ = state.index;
    g->core_.emplace(std::move(o), Params{});
    LOGOS_TRY_VOID(g->work());
    // With other voters it would have to ask them.
    if (g->core_->role() != Role::LEADER) {
        return make_error(ErrorCode::UNSUPPORTED, "server {} is not alone in its group", settings.id);
    }
    return g;
}

// All that the core asks for.
Expected<void> Group::work()
{
    while (true)
    {
        const Output out = core_->take();
        confirmed_ = std::max(confirmed_, out.apply);
        if (out.writes.empty()) {
            return {};
        }
        LOGOS_TRY_VOID(log_->perform(out.writes, drop_));       // after an error it refuses all that follows
        core_->written(out.writes.back().number);
        // A core that counts on entries that are gone would promise them to others.
        if (core_->begin() != log_->begin()) {
            std::fprintf(stderr, "replication: the log begins with entry %" PRIu64 ", its core has %" PRIu64 "\n", log_->begin(), core_->begin());
            std::terminate();
        }
    }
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

Expected<std::optional<Group::Entry>> Group::next() { return after(has_); }

Expected<std::optional<Group::Entry>> Group::peek()
{
    uint64_t index = has_;
    return after(index);
}

Expected<uint64_t> Group::add(uint8_t kind, std::span<const uint8_t> bytes)
{
    if (kind >= KIND_MEMBERS) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "entries of the kind {} are the group's own", kind);
    }
    if (has_ < confirmed_) {
        LOGOS_TRY(const auto left, peek());
        if (left) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "the state has the entries up to {}, and there are some up to {}", has_, confirmed_);
        }
    }
    auto data = std::make_shared<Entries>();
    data->list.push_back({bytes, 0, kind, 0});      // the write ends before this returns
    if (drop_) {
        core_->dropped(drop_);
    }
    LOGOS_TRY(const uint64_t index, core_->propose(1, std::move(data)));
    LOGOS_TRY_VOID(work());
    if (confirmed_ < index) {
        return make_error(ErrorCode::CONFLICT, "entry {} was written, and is not confirmed", index);
    }
    has_ = index;
    return index;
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
