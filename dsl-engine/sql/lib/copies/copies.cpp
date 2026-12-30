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

#include "copy.hpp"

#include <memoria/replication/group.hpp>
#include <memoria/store/device/block_device.hpp>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <future>
#include <thread>

namespace memoria::sql {

namespace fs = std::filesystem;
using namespace copies_impl;
using replication::Group;
using Clock = std::chrono::steady_clock;

namespace {

constexpr uint64_t FirstSize = uint64_t(4) << 20;       // of the log's file
constexpr size_t   MostHeard = 4096;                    // messages that wait; those after them are lost

void say(uint64_t self, const std::string& text) { std::fprintf(stderr, "copies: server %llu: %s\n", (unsigned long long)self, text.c_str()); }

}

struct Copies::Impl final: Confirmed {
    struct Own {
        Heads heads;
        size_t bytes{};
    };

    Settings set;
    std::string log_path, state_path;
    bool fresh{};
    Kept kept;                          // as the file has it
    std::map<uint32_t, std::shared_ptr<Channel>> attached;      // a Copy goes on its database's thread, with who has it

    std::shared_ptr<Bell> bell = std::make_shared<Bell>();
    std::mutex heard_lock;
    std::vector<replication::Message> heard;
    std::atomic<bool> ends{};
    bool aborts{};                      // written before `ends`
    std::thread thread;
    Expected<void> end;                 // of the thread

    // The group's thread's
    std::unique_ptr<Group> group;
    std::map<uint32_t, Feed> databases;
    std::map<uint64_t, Own> own;        // the entries that this server proposed in own_term
    uint64_t own_term{};
    uint64_t open_from{1};              // the first of them that is not confirmed
    size_t open_bytes{};
    uint32_t next_database{};           // whose pieces go first
    std::string leader;                 // that the databases were told
    std::string trouble;
    bool yields{};
    Clock::time_point state_at{}, try_at{};

    mutable std::mutex status_lock;
    Status status;

    Expected<void> open_group(bool make);
    Expected<void> begin();
    void run();
    Expected<void> step(bool tick);
    uint64_t last() const override { return group->confirmed(); }
    uint64_t term_at(uint64_t index) const override { return group->term_at(index); }
    uint64_t led() const override { return group->leads() ? group->term() : 0; }
    Expected<std::optional<Entry>> entry(uint64_t index) override;
    Expected<void> propose();
    void tell_leader();
    Expected<void> keep(bool now);
    void broken(const Error& why);
    void show_status();
    void leave();
};

// ---- The group's thread

Expected<void> Copies::Impl::open_group(bool make)
{
    Group::Settings s;
    s.id = set.self;
    s.cache_mb = set.cache_mb;
    for (const auto& [id, name]: set.servers) s.voters.push_back(id);
    if (set.links) s.send = [this](replication::Message m) { set.links->send(0, std::move(m)); };
    s.message_bytes = set.entry_bytes;
    s.keep = set.keep;
    s.keep_bytes = ~uint64_t{0};
    s.chance = set.chance;
    store::BlockDevicePtr device;
    if (set.device) {
        LOGOS_TRY(device, set.device(log_path, make));
    }
    else {
        LOGOS_TRY(device, store::FileDevice::open(log_path, {.create = make, .initial_size = make ? FirstSize : 0}));
    }
    LOGOS_TRY(group, Group::open(std::move(device), make, make ? Group::first_state(s) : kept.state, s));
    if (!group->loss().empty()) say(set.self, group->loss());
    own.clear();
    own_term = 0;
    open_bytes = 0;
    yields = false;
    return {};
}

Expected<void> Copies::Impl::begin()
{
    if (fresh) {
        const std::string path = std::exchange(log_path, log_path + ".new");
        std::error_code ec;
        fs::remove(log_path, ec);
        LOGOS_TRY_VOID(open_group(true));
        kept.server = set.self;
        kept.state = group->state();
        LOGOS_TRY_VOID(write_kept(state_path, kept));
        fs::rename(log_path, path, ec);
        if (ec) return make_error(ErrorCode::IO, "can't rename {}: {}", log_path, ec.message());
        log_path = path;
        LOGOS_TRY_VOID(sync_directory(set.directory));
    }
    else {
        LOGOS_TRY_VOID(open_group(false));
    }
    for (auto& [oid, d]: databases) {
        d.cursor = kept.state.index;
        d.on_disk = kept.databases.at(oid).on_disk;
        d.stopped = kept.databases.at(oid).stopped;
    }
    state_at = Clock::now() + set.state_every;
    return {};
}

// Those of this server's lead need not be read.
Expected<std::optional<Confirmed::Entry>> Copies::Impl::entry(uint64_t index)
{
    if (const auto it = own.find(index); it != own.end()) return Entry{it->second.heads, {}};
    LOGOS_TRY(const auto e, group->entry(index));
    if (!e) return std::nullopt;
    LOGOS_TRY(Heads heads, heads_of(e->bytes));
    return Entry{std::move(heads), e->bytes};
}

// One entry of what waits, as long as something does.
Expected<void> Copies::Impl::propose()
{
    while (led() && open_bytes < set.open_bytes && !group->hands_to()) {
        const uint64_t term = group->term();
        auto pieces = waiting(databases, next_database, term, set.entry_bytes);
        if (pieces.empty()) return {};
        Heads heads;
        const auto entry = entry_of(term, pieces, heads);
        auto made = group->propose(KIND_PIECES, entry);
        if (!made) return std::unexpected(std::move(made.error()));
        if (own_term != term) {
            own.clear();
            own_term = term;
            open_bytes = 0;
            open_from = made->index;
        }
        open_bytes += entry.size();
        own.emplace(made->index, Own{std::move(heads), entry.size()});
    }
    return {};
}

void Copies::Impl::tell_leader()
{
    std::string name;
    if (const uint64_t id = group ? group->leader() : 0; id && id != set.self) {
        const auto it = set.servers.find(id);
        name = it == set.servers.end() ? std::format("server {}", id) : it->second;
    }
    if (name == leader) return;
    leader = name;
    for (auto& [oid, d]: databases) (void)d.to->give({.kind = Event::Kind::LEADER, .text = name});
}

// The state's file, if there is something new.
Expected<void> Copies::Impl::keep(bool now)
{
    if (!now && Clock::now() < state_at) return {};
    state_at = Clock::now() + set.state_every;
    Kept k;
    k.server = set.self;
    uint64_t index = group->confirmed();
    for (const auto& [oid, d]: databases) {
        if (d.stopped.empty()) index = std::min(index, d.needs());
        k.databases[oid] = {d.on_disk, d.stopped};
    }
    if (index <= kept.state.index) k.state = kept.state;
    else {
        LOGOS_TRY(k.state, group->state_at(index));
    }
    if (to_text(k) == to_text(kept)) return {};
    LOGOS_TRY_VOID(write_kept(state_path, k));
    kept = std::move(k);
    group->point(kept.state);
    return {};
}

void Copies::Impl::broken(const Error& why)
{
    trouble = to_string(why);
    say(set.self, std::format("the group is to be opened again: {}", trouble));
    for (auto& [oid, d]: databases) {
        if (d.led) d.lose();
    }
    group.reset();
    own.clear();
    open_bytes = 0;
    try_at = Clock::now() + std::chrono::seconds(1);
}

Expected<void> Copies::Impl::step(bool tick)
{
    std::vector<replication::Message> messages;
    {
        const std::lock_guard guard(heard_lock);
        messages = std::exchange(heard, {});
    }
    for (const auto& m: messages) {
        LOGOS_TRY_VOID(group->hear(m));
    }
    if (tick) {
        LOGOS_TRY_VOID(group->tick());
    }
    if (group->term() != own_term || !group->leads()) {
        own.clear();
        open_bytes = 0;
        own_term = 0;
    }
    bool sound = true;
    for (auto& [oid, d]: databases) {
        d.look();
        sound &= d.stopped.empty();
    }
    // Alone in the group it goes on with the others, since nobody else can lead.
    if (!sound && !yields && !group->only_voter()) {
        yields = true;
        group->want_state(false);           // it is a leader till others have its entries, if at all, and Group::leads() is false
    }
    for (auto it = own.lower_bound(open_from); it != own.end() && it->first <= group->confirmed(); ++it) {
        open_bytes -= it->second.bytes;
        open_from = it->first + 1;
    }
    for (auto& [oid, d]: databases) {
        if (d.stopped.empty()) {
            LOGOS_TRY_VOID(d.give(oid, *this));
        }
    }
    own.erase(own.begin(), own.upper_bound(group->confirmed()));     // all that are led here have been told
    tell_leader();
    group->has_all();
    LOGOS_TRY_VOID(propose());
    return {};
}

void Copies::Impl::show_status()
{
    const std::lock_guard guard(status_lock);
    status = group ? Status{group->leader(), group->term(), group->confirmed(), group->end() - 1, group->begin(),
                            group->whole() ? "" : "entries of the log were lost here: this server has no vote until it has them again"}
                   : Status{0, status.term, status.confirmed, status.last, status.kept, trouble};
}

// Another server is to lead, and this one goes when it does: the others need not find out that it is gone.
void Copies::Impl::leave()
{
    const auto till = Clock::now() + set.leave;
    auto next = Clock::now() + set.tick;
    while (group && group->leads() && !group->only_voter() && Clock::now() < till) {
        if (!group->hands_to()) {
            uint64_t to = 0, least = ~uint64_t{0};
            for (const auto& [id, name]: set.servers) {
                const auto lacks = id == set.self ? std::nullopt : group->lacks(id, false);
                if (lacks && *lacks < least) to = id, least = *lacks;
            }
            if (!to) return;                                // nobody hears it
            (void)group->hand_over(to);
        }
        bell->wait_until(std::min(next, till));
        const bool tick = Clock::now() >= next;
        if (tick) next = Clock::now() + set.tick;
        if (auto r = step(tick); !r) broken(r.error());
    }
}

void Copies::Impl::run()
{
    auto next = Clock::now() + set.tick;
    while (!ends.load()) {
        if (!group) {
            if (Clock::now() >= try_at) {
                if (auto r = open_group(false); !r) broken(r.error());
                else trouble.clear();
            }
        }
        if (group) {
            const bool tick = Clock::now() >= next;
            if (tick) next = Clock::now() + set.tick;
            auto r = step(tick);
            if (r) r = keep(false);
            if (!r) broken(r.error());
        }
        if (!group) tell_leader();
        show_status();
        bell->wait_until(group ? next : try_at);
    }
    if (aborts || !group) return;
    leave();
    if (!group) return;
    for (auto& [oid, d]: databases) d.look();
    end = keep(true);
}

// ----

Copies::Copies(): impl_(std::make_unique<Impl>()) {}
Copies::~Copies() { halt(); }

Expected<Database> Copies::open_database(std::string_view path) { return DatabaseAccess::open_copied(path); }

Expected<void> Copies::make_member(const Database& db)
{
    StackAnchor anchor;
    return DatabaseAccess::engine(db).st->make_member();
}

Expected<std::unique_ptr<Copies>> Copies::open(Settings settings)
{
    std::unique_ptr<Copies> c(new Copies());
    Impl& m = *c->impl_;
    m.set = std::move(settings);
    if (!m.set.servers.contains(m.set.self) || !m.set.self) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "server {} is not one of its group's", m.set.self);
    }
    if (m.set.servers.size() > 1 && !m.set.links) return make_error(ErrorCode::INVALID_ARGUMENT, "a group of {} servers needs links", m.set.servers.size());
    const fs::path dir(m.set.directory);
    m.log_path = (dir / "group.log").string();
    m.state_path = (dir / "group.state").string();
    LOGOS_TRY(auto kept, read_kept(m.state_path));
    std::error_code ec;
    const std::string aside = m.log_path + ".new";
    if (kept && !fs::exists(m.log_path, ec) && fs::exists(aside, ec)) {      // a start that was cut short
        fs::rename(aside, m.log_path, ec);
        if (ec) return make_error(ErrorCode::IO, "can't rename {}: {}", aside, ec.message());
        LOGOS_TRY_VOID(sync_directory(m.set.directory));
    }
    const bool log = fs::exists(m.log_path, ec);
    if (kept && !log) return make_error(ErrorCode::CORRUPT_DATA, "{} is gone: this server does not know what it has promised to the others", m.log_path);
    if (!kept && log) return make_error(ErrorCode::CORRUPT_DATA, "{} is gone, and {} is there", m.state_path, m.log_path);
    m.fresh = !kept;
    if (kept) {
        m.kept = std::move(*kept);
        if (m.kept.server != m.set.self) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{} is of server {}, and this one is {}", m.state_path, m.kept.server, m.set.self);
        }
    }
    return c;
}

Expected<std::shared_ptr<Copy>> Copies::attach(uint32_t oid, const memoria::sql::Database& session, Copy::Hooks hooks)
{
    Impl& m = *impl_;
    if (m.thread.joinable() || m.attached.contains(oid)) return make_error(ErrorCode::CONFLICT, "database {} can't be added to the group now", oid);
    auto channel = std::make_shared<Channel>();
    channel->most = m.set.queue_bytes;
    channel->bell = m.bell;
    auto c = CopyAccess::make(session, std::move(channel), std::move(hooks), m.set.piece_bytes, m.set.point_every);
    auto& i = CopyAccess::of(*c);
    if (i.st().copy_role() == CopyRole::alone) return make_error(ErrorCode::INVALID_ARGUMENT, "database {} is not opened by Copies::open_database()", oid);
    const SWMRPlace place = i.st().last_place();
    if (m.fresh) {
        // The group begins with what is there.
        if (i.st().doubt()) {
            LOGOS_TRY_VOID(i.st().settle_doubt(true));
        }
        m.kept.databases[oid].on_disk = place;
    }
    else {
        const auto it = m.kept.databases.find(oid);
        if (it == m.kept.databases.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "the group's state does not know of database {}", oid);
        i.stopped = i.to->stopped = it->second.stopped;
        if (i.stopped.empty()) {
            if (place.number < it->second.on_disk.number) {
                return make_error(ErrorCode::CORRUPT_DATA, "database {} has the transactions up to {}, and had those up to {}", oid, place.number,
                                  it->second.on_disk.number);
            }
            if (i.st().doubt() && place == it->second.on_disk) {
                LOGOS_TRY_VOID(i.st().settle_doubt(true));
            }
        }
    }
    m.attached.emplace(oid, i.to);
    return c;
}

Expected<void> Copies::start()
{
    Impl& m = *impl_;
    if (m.thread.joinable()) return make_error(ErrorCode::CONFLICT, "the group has started already");
    for (const auto& [oid, d]: m.kept.databases) {
        if (!m.attached.contains(oid)) return make_error(ErrorCode::INVALID_ARGUMENT, "database {} of the group's state is not there", oid);
    }
    for (const auto& [oid, c]: m.attached) m.databases[oid].to = c;
    // The group is of the thread that opened it.
    std::promise<Expected<void>> began;
    m.thread = std::thread([&m, &began] {
        auto r = m.begin();
        const bool runs = bool(r);
        began.set_value(std::move(r));
        if (runs) m.run();
        m.group.reset();
    });
    if (auto r = began.get_future().get(); !r) {
        m.thread.join();
        return r;
    }
    if (m.set.links) {
        LOGOS_TRY_VOID(m.set.links->start([&m](uint64_t, replication::Message message) {
            {
                const std::lock_guard guard(m.heard_lock);
                if (m.heard.size() >= MostHeard) return;
                m.heard.push_back(std::move(message));
            }
            m.bell->ring();
        }, [](uint64_t, uint64_t, std::vector<uint8_t>) {}));
    }
    return {};
}

Expected<void> Copies::stop()
{
    Impl& m = *impl_;
    if (!m.thread.joinable()) return {};
    m.ends = true;
    m.bell->ring();
    m.thread.join();
    if (m.set.links) m.set.links->stop();
    return std::move(m.end);
}

void Copies::halt()
{
    impl_->aborts = true;
    (void)stop();
}

Copies::Status Copies::status() const
{
    const std::lock_guard guard(impl_->status_lock);
    return impl_->status;
}

}   // namespace memoria::sql
