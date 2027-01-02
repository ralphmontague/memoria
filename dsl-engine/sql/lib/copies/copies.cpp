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
#include "compared.hpp"
#include "fresh.hpp"
#include "asking.hpp"
#include "states.hpp"

#include <memoria/replication/group.hpp>
#include <memoria/store/device/block_device.hpp>
#include <memoria/store/device/disk_probe.hpp>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <future>
#include <set>
#include <thread>

namespace memoria::sql {

namespace fs = std::filesystem;
using namespace copies_impl;
using replication::Group;
using Proposed = replication::Group::Proposed;
using Clock = std::chrono::steady_clock;

namespace {

constexpr uint64_t FirstSize = uint64_t(4) << 20;       // of the log's file
constexpr uint32_t SystemDatabase = 1;
constexpr size_t   MostHeard = 4096;                    // messages that wait; those after them are lost
constexpr unsigned Silent = 20;                         // ticks. Of a server that has said nothing for so long nobody expects anything

void say(uint64_t self, const std::string& text) { std::fprintf(stderr, "copies: server %llu: %s\n", (unsigned long long)self, text.c_str()); }

std::string server_called(uint64_t id, const GroupServers::One& at) { return std::format("server {} ({})", id, at.host); }
std::string place_of(const GroupServers::One& at) { return at.name.empty() ? std::format("{}:{}", at.host, at.port) : std::format("{}@{}:{}", at.name, at.host, at.port); }

Unexpected was_removed_from(uint64_t self) { return make_error(ErrorCode::CONFLICT, "server {} was removed from its group: another one comes in an empty directory", self); }
Expected<void> not_kept() { return make_error(ErrorCode::CLOSED, "the state's file does not say yet that the statement is done"); }

// Whether they would be in each other's way: at one address, or with certificates that do not tell them apart.
bool one_place(const GroupServers::One& a, const GroupServers::One& b)
{
    const auto same = [](std::string_view x, std::string_view y) {
        const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? char(c + 32) : c; };
        return std::ranges::equal(x, y, {}, lower, lower);
    };
    if (same(a.host, b.host) && a.port == b.port) return true;
    return (!a.name.empty() || !b.name.empty()) && same(a.name.empty() ? a.host : a.name, b.name.empty() ? b.host : b.name);
}

}

struct Copies::Impl final: Confirmed, StateOf {
    struct Own {
        Heads heads;
        size_t bytes{};
        std::optional<DatabaseStatement> statement{};
        std::optional<GroupServers> servers{};
    };
    using Answer = fibers::promise<Expected<void>>;
    struct Asked {
        DatabaseStatement statement;
        Answer answer;
        Proposed made{};
        std::optional<ServersChange> servers{};             // then there is no statement
        std::shared_ptr<uint64_t> number{};                 // of the one that comes
    };
    struct Done {
        Given what;
        std::vector<std::pair<uint32_t, Copy*>> made;       // whoever waits for the answer has them
        std::string failed;
        Answer answer;
    };

    Settings set;
    std::string log_path, state_path;
    bool fresh{};
    Kept kept;                          // as the file has it
    std::map<uint32_t, std::shared_ptr<Channel>> attached;      // a Copy goes on its database's thread, with who has it

    std::map<uint32_t, std::string> names;
    States states{*this};
    std::atomic<bool> taking{};         // a state came, and its files are being put in their places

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
    bool yields{}, asks_state{};
    Asking asking;
    bool for_entries{};                 // the last one that was asked for was wanted for them too
    std::string not_asked;              // why no copy is asked for though it is time, last
    std::set<uint32_t> held;            // databases that differ again, as the log has it
    Clock::time_point hands_at{};       // the lead is not given away for a damaged database before this
    unsigned alone{};                   // ticks since another server led
    std::string stays;                  // why it leads on with a damaged database, last
    std::optional<Clock::time_point> broken_from;
    std::string said;                   // the last trouble that the log has, and when
    Clock::time_point said_at{};
    Clock::time_point state_at{}, try_at{};

    // Statements on databases
    std::deque<Asked> under;            // that this server proposed, and has not done yet
    uint64_t looked{}, statements_done{};       // up to which entry they were looked for, and done
    bool given{};                       // one is being done
    std::optional<Answer> kept_answer;  // of the one that was done, when the state's file has it
    // Shared with who asks and does
    std::mutex statements_lock;
    std::deque<Asked> asked;
    std::optional<Given> to_do;
    std::optional<fibers::promise<void>> waits;
    std::optional<Done> was_done;
    uint64_t unlisted{};                // the entry of the statement whose database is not served yet as it says, 0: none
    bool no_statements{}, nobody{};     // nobody: the group's thread has ended

    // Databases that were opened again, or can't be.
    struct Again {
        uint32_t oid{};
        Copy* part{};                   // none: why not. Whoever waits for the answer has it: its store is closed on the thread that opened it, which is not the group's
        std::string why;
        Answer answer;
        bool useless{};
    };
    std::deque<Again> again;            // with statements_lock

    // The group's servers (docs/group-servers-design.md)
    GroupServers servers;               // as the entry `servers_at` has them
    uint64_t servers_at{};
    GroupServers without_moves;         // the same, as the group has them
    Moves moves;
    Proposed listing{};                 // the last list that this server proposed
    std::map<uint64_t, unsigned> silent;        // while it leads: for how many ticks each server has not answered
    std::string waits_for;              // what the next step to the list waits for, and whose it is
    uint64_t waits_at{};
    std::string in_vain;                // why this server, which begins with nothing, gets nothing
    std::string removed;                // why this server is none of them any more
    std::atomic<uint64_t> removed_by{}; // who says so
    GroupServers servers_told;          // with status_lock

    FreshReads fresh_reads;
    Bounds bounds;
    copies_impl::Compared compared;
    std::atomic<uint32_t> last_oid{};   // of all databases that there ever were
    uint64_t last_statement{};          // the entry of the last one that was given: this server may show it
    struct Said {
        uint64_t entry{}, at{};
    };
    std::deque<Said> saids;             // what was confirmed when, as the leader said: one for each tick

    mutable std::mutex status_lock;
    Status status;

    const std::shared_ptr<replication::Proof> proof = std::make_shared<replication::Proof>();     // over all openings of the group
    const std::shared_ptr<std::atomic<uint64_t>> confirmed = std::make_shared<std::atomic<uint64_t>>(0);

    Expected<void> open_group(bool make);
    Expected<void> begin();
    void run();
    Expected<void> step(bool tick);
    uint64_t last() const override { return group->confirmed(); }
    uint64_t term_at(uint64_t index) const override { return group->term_at(index); }
    uint64_t led() const override { return group->leads() ? group->term() : 0; }
    Expected<std::optional<Entry>> entry(uint64_t index, bool bytes) override;
    Expected<void> propose();
    uint64_t done() const override { return statements_done; }
    Expected<void> statements();
    void take_done();
    void take_again();
    Expected<void> goes_on(uint32_t oid, Copy& part);
    void opened(uint32_t oid, Copy& part);
    void take_state(Done& d);
    void begin_taking();
    void offer_state();
    void to_be_done(Given g);
    void tell_places(bool tick);
    uint64_t listed();                  // up to which entry the statements are done and served
    void tell(uint64_t entry, Expected<void> r);
    std::string server_name(uint64_t id) const;
    void begin_servers();
    void servers_are(GroupServers now, uint64_t entry);
    Expected<std::pair<GroupServers, uint64_t>> servers_after(const ServersChange& c) const;
    bool list_under_way() const { return listing.term == group->term() && listing.index > servers_at; }
    bool list_known() const { return looked == group->confirmed() && !list_under_way(); }       // all lists that are confirmed were looked at
    Expected<void> propose_list(GroupServers next, std::optional<Asked> asks);
    Expected<void> mind_servers();
    void go(uint64_t by);
    void tell_removed();
    Expected<Group::Proposed> add(uint8_t kind, std::span<const uint8_t> entry);
    void keep_own(const Proposed& made, Own what);
    Expected<void> goes(const DatabaseStatement& s) const;
    Expected<std::optional<Kept>> state_now() override;
    Expected<std::optional<Kept>> state_after(uint64_t index) override;
    Kept what_is_here() override;
    std::map<uint32_t, Feed>& feeds() override { return databases; }
    const std::string& directory() const override { return set.directory; }
    std::chrono::milliseconds patience() const override { return 50 * set.tick; }
    bool may_ask(bool lacks) override;
    Expected<void> has_room(const Kept& state) override;
    void took(const Kept& state, const Expected<void>& r) override;
    Asking::Settings pauses() const { return {set.copies_first, set.copies_most, set.copies_calm}; }
    std::vector<uint32_t> lost() const;
    uint64_t heir();
    Expected<void> mind_damage();
    Expected<void> disk_takes(const std::vector<uint32_t>& these);
    std::string called(uint32_t oid) const;
    void no_answers();
    void unknown(std::string_view why);
    std::shared_ptr<Channel> channel_for() const;
    void tell_leader();
    void compare();
    Expected<void> keep(bool now);
    void broken(const Error& why);
    void close_group(std::string_view why);
    void show_status();
    void tell_fresh(bool tick);
    void leave();
};

// ---- The group's servers (docs/group-servers-design.md)

GroupServers GroupServers::connected() const
{
    GroupServers r = *this;
    for (const auto& [id, one]: all) {
        if (one.goes && std::ranges::any_of(all, [&](const auto& x) { return !x.second.goes && one_place(x.second, one); })) r.all.erase(id);
    }
    return r;
}

GroupServers Moves::of(GroupServers list)
{
    std::erase_if(all, [&](const auto& x) {
        const auto& [id, m] = x;
        const auto it = list.all.find(id);
        if (it == list.all.end() || it->second.host != m.from.host || it->second.port != m.from.port || it->second.name != m.from.name) return true;
        const bool goes = it->second.goes;
        it->second = m.to;
        it->second.goes = goes;
        return false;
    });
    return list;
}

namespace {
// Whether `said` counts, and not the list in the state's file.
bool counts_said(const Kept& kept, const std::map<uint64_t, GroupServers::One>& said, bool follows)
{
    return kept.servers.all.empty() || !follows || (!kept.servers_at && !said.empty());
}
GroupServers list_of(const Kept& kept, const std::map<uint64_t, GroupServers::One>& said, bool follows)
{
    GroupServers r = kept.servers;
    if (!counts_said(kept, said, follows)) return r;
    r.all = said;
    // Who begins with nothing knows of nobody that he was removed.
    if (!kept.begins) for (const auto& [id, at]: said) r.highest = std::max(r.highest, id);
    const auto& members = kept.state.members.members;
    for (const auto* ids: {&members.voters, &members.learners}) for (const uint64_t id: *ids) r.highest = std::max(r.highest, id);
    return r;
}
}

Expected<Copies::At> Copies::at(const std::string& directory, const std::map<uint64_t, GroupServers::One>& said, bool joins)
{
    LOGOS_TRY(auto kept, read_kept((fs::path(directory) / "group.state").string()));
    At r{.there = bool(kept)};
    if (!kept) kept.emplace().begins = joins;
    r.server = kept->server;
    r.begins = kept->begins;
    r.removed = kept->removed;
    for (const auto& [oid, d]: kept->databases) if (!d.name.empty()) r.names.push_back(d.name);
    r.servers = kept->moves.of(list_of(*kept, said, true));
    r.index = kept->state.index;
    return r;
}

Expected<std::vector<uint64_t>> Copies::move(const std::string& directory, const std::map<uint64_t, GroupServers::One>& to)
{
    const auto path = (fs::path(directory) / "group.state").string();
    LOGOS_TRY(auto kept, read_kept(path));
    const auto bad = [](std::string why) { return make_error(ErrorCode::INVALID_ARGUMENT, "{}", why); };
    if (!kept) return bad("it has no state of a group");
    if (kept->removed) return was_removed_from(kept->server);
    if (kept->begins || kept->servers.all.empty()) return bad("it has no list of its group's servers yet, and is to be started with --copies");
    std::vector<uint64_t> r;
    GroupServers next = kept->moves.of(kept->servers);
    for (const auto& [id, at]: to) {
        const auto it = next.all.find(id);
        if (it == next.all.end()) return bad(next.removed(id) ? std::format("server {} was removed from the group", id) : std::format("the group has no server {}", id));
        if (it->second.host == at.host && it->second.port == at.port && it->second.name == at.name) continue;
        const bool goes = it->second.goes;
        it->second = at;
        it->second.goes = goes;
        const auto& from = kept->servers.all.at(id);
        if (from.host == at.host && from.port == at.port && from.name == at.name) kept->moves.all.erase(id);      // it was changed before, and is as it was
        else kept->moves.all[id] = {from, at};
        r.push_back(id);
    }
    for (const auto& [a, x]: next.all) for (const auto& [b, y]: next.all) {
        if (a < b && !x.goes && !y.goes && one_place(x, y)) return bad(std::format("servers {} and {} would have one address or one name", a, b));
    }
    if (!r.empty()) { LOGOS_TRY_VOID(write_kept(path, *kept)); }
    return r;
}

// The list that counts, before the group's thread begins.
void Copies::Impl::begin_servers()
{
    without_moves = list_of(kept, set.servers, bool(set.follows));
    moves = kept.moves;
    servers = moves.of(without_moves);
    servers_at = kept.servers_at;
    if (!counts_said(kept, set.servers, bool(set.follows)) && !set.servers.empty()) {
        // What was said at the start is of an earlier time.
        for (const auto& [id, at]: servers.all) {
            const auto it = set.servers.find(id);
            if (it != set.servers.end() && it->second.host == at.host && it->second.port == at.port && it->second.name == at.name) continue;
            say(set.self, std::format("the group has {} at {}, and not {}", server_called(id, at), place_of(at), it == set.servers.end() ? "nowhere" : "at " + place_of(it->second)));
        }
        for (const auto& [id, at]: set.servers) {
            if (!servers.all.contains(id)) say(set.self, std::format("the group has no {}{}", server_called(id, at), servers.removed(id) ? " any more" : ""));
        }
    }
    const std::lock_guard guard(status_lock);
    servers_told = servers;
}

std::string Copies::Impl::server_name(uint64_t id) const
{
    const auto it = servers.all.find(id);
    return it == servers.all.end() ? std::format("server {}", id) : server_called(id, it->second);
}

// A list that is confirmed.
void Copies::Impl::servers_are(GroupServers now, uint64_t entry)
{
    without_moves = now;
    now = moves.of(std::move(now));
    for (const auto& [id, at]: now.all) {
        const auto was = servers.all.find(id);
        if (was == servers.all.end()) say(set.self, std::format("{} comes to the group, at {}", server_called(id, at), place_of(at)));
        else if (at.goes && !was->second.goes) say(set.self, std::format("{} is to leave the group", server_called(id, at)));
        else if (at != was->second) say(set.self, std::format("{} is at {} now", server_called(id, at), place_of(at)));
    }
    for (const auto& [id, at]: servers.all) if (!now.all.contains(id)) say(set.self, std::format("{} is none of the group's any more", server_called(id, at)));
    servers = std::move(now);
    servers_at = entry;
    state_at = {};                  // by this it begins next time
    {
        const std::lock_guard guard(status_lock);
        servers_told = servers;
    }
    if (servers.removed(set.self)) go(0);
    else if (set.follows) set.follows(servers);
}

// Of a server that leads, and whose list is the last one. With the number of the one that comes.
Expected<std::pair<GroupServers, uint64_t>> Copies::Impl::servers_after(const ServersChange& c) const
{
    if (!set.follows || !set.links) return sql_error("55000", "this server has no way to other ones");
    GroupServers next = servers;
    const auto& members = group->members();
    for (const auto* ids: {&members.voters, &members.learners}) for (const uint64_t id: *ids) {
        // The list is this server's command line, and the group never had one.
        if (!servers.all.contains(id)) return sql_error("55000", std::format("server {} is one of the group's, and this server has no address of it", id));
    }
    const auto comes = [&](uint64_t id) { const auto it = servers.all.find(id); return it != servers.all.end() && !it->second.goes && !members.votes(id); };
    const bool takes_back = comes(c.goes) && !c.comes;
    for (const auto& [id, at]: servers.all) {
        if (takes_back || (!at.goes && !comes(id))) continue;
        return sql_error("55000", std::format("{} still {}{}", server_called(id, at), at.goes ? "goes" : "comes", at.goes ? "" : ". It can be taken back"));
    }
    if (c.goes) {
        const auto it = next.all.find(c.goes);
        if (it == next.all.end()) {
            return sql_error("42704", servers.removed(c.goes) ? std::format("server {} was removed already", c.goes) : std::format("the group has no server {}", c.goes));
        }
        // One that the group's members do not know yet is not waited for.
        if (members.has(c.goes)) it->second.goes = true;
        else next.all.erase(it);
        // Who was to go for it, and is still there.
        if (takes_back) for (auto& [id, at]: next.all) if (id != c.goes && members.votes(id)) at.goes = false;
    }
    if (c.moves && !next.all.contains(c.moves)) {
        return sql_error("42704", servers.removed(c.moves) ? std::format("server {} was removed already", c.moves) : std::format("the group has no server {}", c.moves));
    }
    uint64_t number = c.moves;
    if (c.comes) {
        if (c.comes->host.empty() || !c.comes->port) return sql_error("22023", "a server needs a host and a port");
        for (const auto& [id, at]: next.all) {
            if (id == c.moves || !one_place(at, *c.comes)) continue;
            if (!at.goes) return sql_error("42710", std::format("{} has this address or this name", server_called(id, at)));
            // Also one that this server, which leads since a moment, has not heard yet.
            const auto n = silent.find(id);
            if (id == set.self || n == silent.end() || n->second < Silent) {
                return sql_error("42710", std::format("{} has this address or this name, and is to be stopped first", server_called(id, at)));
            }
        }
        if (!c.moves) number = ++next.highest;
        next.all[number] = *c.comes;
        next.all[number].goes = false;
    }
    if (std::ranges::all_of(next.all, [](const auto& x) { return x.second.goes; })) return sql_error("55000", std::format("server {} is the last one of its group", c.goes));
    if (next == servers) return sql_error("22023", "nothing is to change");
    if (c.goes && !c.comes && !takes_back) {
        size_t votes = 0, here = 0;
        for (const uint64_t id: members.voters) {
            if (id == c.goes) continue;
            votes++;
            here += group->answers(id);
        }
        if (here < votes / 2 + 1) return sql_error("55000", std::format("of the {} servers that would be left {} answer", votes, here));
    }
    return std::pair(std::move(next), number);
}

// An entry of this server's, in the term in which it leads.
void Copies::Impl::keep_own(const Proposed& made, Own what)
{
    if (own_term != made.term) {
        own.clear();
        own_term = made.term;
        open_bytes = 0;
        open_from = made.index;
    }
    open_bytes += what.bytes;
    own.emplace(made.index, std::move(what));
}

Expected<void> Copies::Impl::propose_list(GroupServers next, std::optional<Asked> asks)
{
    const uint64_t term = group->term();
    auto made = add(KIND_SERVERS, entry_of(term, next));
    if (made) {
        listing = *made;
        keep_own(*made, Own{{term, {}}, 0, std::nullopt, std::move(next)});
        if (asks) asks->made = *made;
    }
    if (asks) under.push_back(std::move(*asks));            // after an error it may be in the log all the same
    if (!made) return std::unexpected(std::move(made.error()));
    return {};
}

// The next step from who is in the group to who is to be (docs/group-servers-design.md, 15). With each tick.
Expected<void> Copies::Impl::mind_servers()
{
    waits_for.clear();
    waits_at = 0;
    if (!set.follows || set.alone || !group->leads()) {
        silent.clear();
        return {};
    }
    const replication::Members members = group->members();
    std::erase_if(silent, [&](const auto& x) { return !members.has(x.first); });
    for (const auto* ids: {&members.voters, &members.learners}) for (const uint64_t id: *ids) {
        unsigned& n = silent[id];
        n = group->answers(id) ? 0 : n + 1;
    }
    // Of addresses that were changed here while all were stopped the others are to hear.
    if (!moves.all.empty() && group->changed() && !group->hands_to() && list_known()) {
        waits_at = set.self;
        waits_for = "the new addresses are not confirmed yet";
        return propose_list(servers, {});
    }
    // Nothing is carried out by what this server alone was told at its start.
    if (!servers_at) return {};
    const auto stays = [&](uint64_t id) { const auto it = servers.all.find(id); return it != servers.all.end() && !it->second.goes; };
    if (group->changed() && members.learners.empty() && members.voters.size() == servers.all.size() && std::ranges::all_of(members.voters, stays)) return {};
    const auto waits = [&](uint64_t id, std::string what) -> Expected<void> {
        waits_at = id;
        waits_for = std::move(what);
        return {};
    };
    const std::string confirmed = "the last change is not confirmed yet";
    if (group->hands_to()) return waits(set.self, std::format("{} is to lead", server_name(group->hands_to())));
    if (!list_known() || !group->changed()) return waits(set.self, confirmed);
    using enum replication::Change;
    // Nothing else is done after that, whether it could be or has to wait.
    const auto change = [&](replication::Change what, uint64_t id) -> Expected<void> {
        auto r = group->change(what, id);
        if (r) {
            say(set.self, std::format("{} {}", server_name(id), what == ADD_LEARNER ? "gets what the group has, and has no vote yet" : what == MAKE_VOTER ? "gets its vote" : "is removed from the group"));
            return waits(id, confirmed);
        }
        if (!has_error_code(r.error(), ErrorCode::CONFLICT) && !has_error_code(r.error(), ErrorCode::INVALID_ARGUMENT)) return r;
        if (what == MAKE_VOTER && !group->answers(id)) return waits(id, std::format("{} does not answer: it may not have been started yet", server_name(id)));
        if (what == MAKE_VOTER && group->gives(id)) return waits(id, std::format("{} gets the databases", server_name(id)));
        return waits(id, std::string(r.error().message()));
    };
    for (const uint64_t id: members.learners) if (!stays(id)) return change(REMOVE, id);
    // One that is of no use to a majority goes before another one comes.
    for (const uint64_t id: members.voters) {
        if (stays(id) || group->answers(id)) continue;
        if (silent[id] >= Silent) return change(REMOVE, id);
        return waits(id, std::format("{} is to go, and may still answer", server_name(id)));
    }
    for (const auto& [id, at]: servers.all) if (!at.goes && !members.has(id)) return change(ADD_LEARNER, id);
    for (const uint64_t id: members.learners) {
        LOGOS_TRY_VOID(change(MAKE_VOTER, id));
        if (!group->changed()) return {};
    }
    if (!members.learners.empty()) return {};
    for (const uint64_t id: members.voters) if (!stays(id) && id != set.self) return change(REMOVE, id);
    if (!stays(set.self)) {
        const uint64_t to = heir();
        (void)waits(set.self, to ? std::format("{} is to lead, and to remove this one", server_name(to)) : "none of the servers that stay could lead now");
        if (!to || !stays(to) || Clock::now() < hands_at) return {};
        hands_at = Clock::now() + 100 * set.tick;
        say(set.self, std::format("this server is to leave the group, and {} is to lead it", server_name(to)));
        return group->hand_over(to);
    }
    GroupServers next = servers;
    std::erase_if(next.all, [&](const auto& x) { return !members.has(x.first); });
    if (next == servers) return {};
    (void)waits(set.self, confirmed);
    return propose_list(std::move(next), {});
}

// The others have a list without this server, as `by` says; 0: it has that list itself. It is over for its databases and for the directory.
void Copies::Impl::go(uint64_t by)
{
    removed = by ? std::format("server {} was removed from its group, as {} says", set.self, server_name(by)) : std::format("server {} was removed from its group", set.self);
    say(set.self, removed);
    trouble = removed;
    {
        // Before the databases hear of it.
        const std::lock_guard guard(status_lock);
        status.removed = true;
        status.trouble = removed;
    }
    close_group(removed);
    taking = false;                 // whoever puts the files in their places hears from tell_removed()
    kept.removed = true;
    if (auto r = write_kept(state_path, kept); !r) say(set.self, std::format("the state's file does not say so: {}", to_string(r.error())));
    bell->ring();
}

// Till all have heard it, those too that come while it is known.
void Copies::Impl::tell_removed()
{
    for (auto& [oid, d]: databases) {
        (void)d.look();
        if (d.stopped.empty() && d.heard != d.to && d.to->give({.kind = Event::Kind::REMOVED, .text = removed})) d.heard = d.to;
    }
    std::deque<Asked> now;
    {
        const std::lock_guard guard(statements_lock);
        now = std::exchange(asked, {});
        if (was_done) was_done->answer.set_value(not_kept());
        was_done.reset();
    }
    for (auto& a: now) a.answer.set_value(sql_error("57P01", removed));
}

// ---- The group's thread

Expected<void> Copies::Impl::open_group(bool make)
{
    Group::Settings s;
    s.id = set.self;
    s.cache_mb = set.cache_mb;
    for (const auto& [id, at]: servers.all) s.voters.push_back(id);
    if (set.links) s.send = [this](replication::Message m) { set.links->send(0, std::move(m)); };
    s.message_bytes = set.entry_bytes;
    s.keep = set.keep;
    s.keep_bytes = set.keep_bytes;
    s.states = &states;
    s.joins = s.begins = kept.begins;
    s.alone = set.alone;
    s.taken = kept.taken;
    s.chance = set.chance;
    s.tick = set.tick;
    s.proof = proof;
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
    yields = asks_state = false;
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
        if (!kept.begins) kept.servers = servers;
        LOGOS_TRY_VOID(write_kept(state_path, kept));
        fs::rename(log_path, path, ec);
        if (ec) return make_error(ErrorCode::IO, "can't rename {}: {}", log_path, ec.message());
        log_path = path;
        LOGOS_TRY_VOID(sync_directory(set.directory));
    }
    else {
        LOGOS_TRY_VOID(open_group(false));
    }
    looked = kept.state.index;
    statements_done = kept.done;
    for (auto& [oid, d]: databases) {
        d.cursor = kept.state.index;
        d.has({}, kept.databases.at(oid).on_disk);
        d.stopped = kept.databases.at(oid).stopped;
    }
    state_at = Clock::now() + set.state_every;
    return {};
}

// Those of this server's lead need not be read.
Expected<std::optional<Confirmed::Entry>> Copies::Impl::entry(uint64_t index, bool bytes)
{
    if (const auto it = own.find(index); it != own.end() && !bytes) return Entry{it->second.heads, {}, bool(it->second.statement), bool(it->second.servers)};
    LOGOS_TRY(const auto e, group->entry(index));
    if (!e) return std::nullopt;
    if (e->kind == KIND_DATABASES) {
        LOGOS_TRY(const auto s, statement_of(e->bytes));
        return Entry{{s.first, {}}, e->bytes, true};
    }
    if (e->kind == KIND_SERVERS) {
        LOGOS_TRY(const auto s, servers_of(e->bytes));
        return Entry{{s.first, {}}, e->bytes, false, true};
    }
    LOGOS_TRY(Heads heads, heads_of(e->bytes));
    return Entry{std::move(heads), e->bytes};
}

// ---- Statements on databases

void Copies::Impl::unknown(std::string_view why)
{
    for (auto& a: std::exchange(under, {})) {
        a.answer.set_value(sql_error("40003", std::format("it is not known whether the statement will be done: {}", why)));
    }
}

// How far each database is this server knows by itself, and something may have been confirmed in this very step.
Expected<Group::Proposed> Copies::Impl::add(uint8_t kind, std::span<const uint8_t> entry)
{
    group->has_all();
    return group->propose(kind, entry);
}

// The next confirmed one is given to who does it, one after another; what is asked for is proposed.
Expected<void> Copies::Impl::statements()
{
    take_done();
    if (!under.empty() && under.front().made.term != led()) unknown("this server does not lead the group any more");
    const uint64_t last = group->leads() ? group->confirmed() : std::min(group->confirmed(), bounds.statements());
    while (!given && looked < last) {
        LOGOS_TRY(const auto e, entry(looked + 1, false));
        if (e && e->statement && looked + 1 > statements_done) {
            const uint64_t at = looked + 1;
            Given g{looked + 1, {}};
            if (const auto it = own.find(looked + 1); it != own.end()) g.statement = *it->second.statement;
            else {
                LOGOS_TRY(auto s, statement_of(e->bytes));
                g.statement = std::move(s.second);
            }
            if (auto r = goes(g.statement); !r) {
                // It was made when its server did not know of an earlier one. All servers have the same names here.
                statements_done = at;
                tell(at, std::move(r));
                looked++;
                continue;
            }
            given = true;
            last_statement = at;
            to_be_done(std::move(g));
        }
        if (e && e->servers && looked + 1 > servers_at) {
            const uint64_t at = looked + 1;
            if (const auto it = own.find(at); it != own.end()) servers_are(*it->second.servers, at);
            else {
                LOGOS_TRY(auto s, servers_of(e->bytes));
                servers_are(std::move(s.second), at);
            }
            if (!removed.empty()) return {};
            tell(at, {});
        }
        looked++;
    }
    std::deque<Asked> now;
    {
        const std::lock_guard guard(statements_lock);
        if (led() && group->hands_to()) return {};
        now = std::exchange(asked, {});
    }
    std::deque<Asked> later;
    for (auto& a: now) {
        if (!led()) {
            a.answer.set_value(sql_error("25006", "cannot execute the statement: this server does not lead the group"));
            continue;
        }
        const uint64_t term = group->term();
        if (a.servers) {
            // The new list is made of the last one, which may be in an entry that was not looked at, or is not confirmed.
            if (!list_known()) {
                later.push_back(std::move(a));
                continue;
            }
            auto next = servers_after(*a.servers);
            if (!next) {
                a.answer.set_value(std::unexpected(std::move(next.error())));
                continue;
            }
            *a.number = next->second;
            LOGOS_TRY_VOID(propose_list(std::move(next->first), std::move(a)));
            continue;
        }
        auto made = add(KIND_DATABASES, entry_of(term, a.statement));
        if (!made) {
            under.push_back(std::move(a));                  // it may be in the log all the same
            return std::unexpected(std::move(made.error()));
        }
        keep_own(*made, Own{{term, {}}, 0, a.statement});
        a.made = *made;
        under.push_back(std::move(a));
    }
    if (!later.empty()) {
        const std::lock_guard guard(statements_lock);
        for (auto& a: later) asked.push_back(std::move(a));
    }
    return {};
}

void Copies::Impl::to_be_done(Given g)
{
    std::optional<fibers::promise<void>> wake;
    {
        const std::lock_guard guard(statements_lock);
        unlisted = g.entry;
        to_do = std::move(g);
        wake = std::exchange(waits, std::nullopt);
    }
    if (wake) wake->set_value();
}

void Copies::Impl::take_done()
{
    std::optional<Done> d;
    {
        const std::lock_guard guard(statements_lock);
        d = std::exchange(was_done, std::nullopt);
    }
    if (!d) return;
    if (d->what.state) return take_state(*d);
    given = false;
    statements_done = d->what.entry;
    const uint32_t oid = d->what.statement.oid;
    using What = DatabaseStatement::What;
    last_oid = std::max(last_oid.load(), oid);
    if (d->what.statement.what != What::DROP) names[oid] = d->what.statement.name;
    if (d->what.statement.what == What::DROP) {
        databases.erase(oid);
        names.erase(oid);
    }
    else if (!d->failed.empty()) {
        Feed& f = databases[oid];
        if (!f.to) f.to = channel_for();
        f.stopped = d->failed;
    }
    else if (!d->made.empty()) {
        auto& i = CopyAccess::of(*d->made.front().second);
        if (databases.contains(oid)) opened(oid, *d->made.front().second);
        else {
            Feed f;
            f.to = i.to;
            f.cursor = d->what.entry;
            f.has({}, i.place);
            f.after = group ? group->end() - 1 : 0;
            databases[oid] = std::move(f);
            (void)i.to->give({.kind = Event::Kind::LEADER, .text = leader});
        }
    }
    if (taking) {
        // The state's file is written when the files that came are in their places.
        d->answer.set_value(not_kept());
        return offer_state();
    }
    kept_answer = std::move(d->answer);
    tell(d->what.entry, d->failed.empty() ? Expected<void>{} : sql_error("58030", d->failed));
}

void Copies::Impl::take_again()
{
    std::deque<Again> now;
    {
        const std::lock_guard guard(statements_lock);
        now = std::exchange(again, {});
    }
    for (auto& a: now) {
        if (a.part) {
            a.answer.set_value(goes_on(a.oid, *a.part));
            continue;
        }
        if (const auto d = databases.find(a.oid); d != databases.end()) {
            Feed& f = d->second;
            f.stopped = a.why;
            f.to->sick = false;
            asking.of(a.oid).useless = a.useless;
            say(set.self, std::format("{} is asked of the server that leads: {}", called(a.oid), a.why));
        }
        a.answer.set_value(Expected<void>{});
    }
}

// It has what its file has. All after that comes once more, also what it had applied and not made durable.
Expected<void> Copies::Impl::goes_on(uint32_t oid, Copy& part)
{
    const auto it = databases.find(oid);
    if (it == databases.end()) return make_error(ErrorCode::CONFLICT, "the group has no database {} any more", oid);
    Feed& old = it->second;
    if (const auto why = old.look(); !why.empty() && old.led && group) broken(make_error(ErrorCode::CONFLICT, "this server gives up the lead: {}", why).error());
    if (!old.stopped.empty() && !old.sick()) return make_error(ErrorCode::CONFLICT, "it comes from another server: {}", old.stopped);
    auto& i = CopyAccess::of(part);
    if (i.place.number < old.on_disk.number) {
        return make_error(ErrorCode::CORRUPT_DATA, "its file has the transactions up to {}, and had those up to {}", i.place.number, old.on_disk.number);
    }
    opened(oid, part);
    return {};
}

// One that had another channel. It may have had something in its queue, and passes over what it has.
void Copies::Impl::opened(uint32_t oid, Copy& part)
{
    auto& i = CopyAccess::of(part);
    Feed& old = databases.at(oid);
    Feed f;
    f.to = i.to;
    f.cursor = old.needs();
    f.has({}, i.to->doubt ? old.on_disk : i.place);
    f.after = group ? group->end() - 1 : 0;
    const bool known = i.to->doubt && *i.to->doubt == old.on_disk;
    // Its last commit may be in no log. That is known when there is a later term, which a server alone begins by opening the group again.
    yields |= i.to->doubt && !known;
    old = std::move(f);
    if (known) (void)i.to->give({.kind = Event::Kind::CONFIRMED});
    (void)i.to->give({.kind = Event::Kind::LEADER, .text = leader});
}

// Who proposed the entry, if it was this server in this term.
void Copies::Impl::tell(uint64_t entry, Expected<void> r)
{
    const auto it = std::ranges::find_if(under, [&](const Asked& a) { return a.made.index == entry && a.made.term == own_term; });
    if (it == under.end()) return;
    it->answer.set_value(std::move(r));
    under.erase(it);
}

// Whether it can be done after those before it: nothing but what each server knows is asked.
Expected<void> Copies::Impl::goes(const DatabaseStatement& s) const
{
    using What = DatabaseStatement::What;
    const bool there = names.contains(s.oid);
    if (s.what == What::MAKE && there) return sql_error("40001", "another server made a database at the same time: try again");
    if (s.what != What::MAKE && !there) return sql_error("3D000", "the database does not exist any more");
    if (s.what == What::DROP) return {};
    for (const auto& [oid, name]: names) {
        if (oid != s.oid && !name.empty() && name == s.name) return sql_error("42P04", std::format("database \"{}\" already exists", name));
    }
    return {};
}

// The thread ends: whoever waits for it is let go.
void Copies::Impl::no_answers()
{
    unknown("the server stops");
    fresh_reads.end();
    if (auto a = std::exchange(kept_answer, std::nullopt)) a->set_value(not_kept());
    const std::lock_guard guard(statements_lock);
    nobody = true;
    if (was_done) was_done->answer.set_value(not_kept());
    was_done.reset();
    for (auto& a: std::exchange(asked, {})) a.answer.set_value(sql_error("57P01", "the server stops"));
    for (auto& a: std::exchange(again, {})) a.answer.set_value(sql_error("57P01", "the server stops"));
}

std::shared_ptr<Channel> Copies::Impl::channel_for() const
{
    auto c = std::make_shared<Channel>();
    c->most = set.queue_bytes;
    c->bell = bell;
    c->proof = proof;
    c->confirmed = confirmed;
    return c;
}

// ---- A state (docs/msqld-copies-design.md, 16)

// Of a server that was elected: what its state's file could have now. It may need the one that asks for its first entry to be confirmed, before which it
// does not lead (Group::leads()). What is confirmed is so in any case.
Expected<std::optional<Kept>> Copies::Impl::state_now()
{
    if (group->leader() != set.self || given) return std::nullopt;
    uint64_t index = std::min(group->confirmed(), looked);
    for (const auto& [oid, d]: databases) index = std::min(index, d.needs());
    return state_after(index);
}

Expected<std::optional<Kept>> Copies::Impl::state_after(uint64_t index)
{
    // What was confirmed in this very step is not in `names` and `servers` yet.
    if (group->leader() != set.self || given || index > std::min(group->confirmed(), looked) || index + 1 < group->begin()) return std::nullopt;
    Kept k;
    LOGOS_TRY(k.state, group->state_at(index));
    k.done = statements_done;
    k.last_oid = last_oid;
    k.servers = servers;
    k.servers_at = servers_at;
    for (const auto& [oid, d]: databases) k.databases[oid] = {d.on_disk, {}, names[oid]};
    return k;
}

// ---- How often one is asked for (docs/self-healing-design.md, 5)

std::string Copies::Impl::called(uint32_t oid) const
{
    const auto it = names.find(oid);
    return oid == SystemDatabase ? "the system database" : std::format("database {}", it == names.end() || it->second.empty() ? std::to_string(oid) : it->second);
}

// None: the entries that this server lacks are in no log any more.
std::vector<uint32_t> Copies::Impl::lost() const
{
    std::vector<uint32_t> r;
    for (const auto& [oid, d]: databases) if (d.lost()) r.push_back(oid);
    return r;
}

bool Copies::Impl::may_ask(bool lacks)
{
    const auto now = Clock::now();
    auto these = lost();
    bool due = false;
    for (const uint32_t oid: these) {
        const bool differs = databases.at(oid).to->differs, now_due = asking.next(oid, differs, pauses(), now) <= now;
        due |= now_due;
        if (!now_due && differs && asking.of(oid).came && held.insert(oid).second) {
            say(set.self, std::format("{} differs from the others' again after a copy: no other one is asked for within {} minutes of that. This is to be looked at: {}",
                                      called(oid), std::chrono::duration_cast<std::chrono::minutes>(set.copies_calm).count(), databases.at(oid).stopped));
        }
    }
    // No database goes on without them, whichever of the others waits.
    lacks |= these.empty();
    if (lacks) due |= asking.next(Asking::Entries, false, pauses(), now) <= now;
    if (!due) return false;
    auto r = disk_takes(these);
    std::string why = r ? "" : to_string(r.error());
    if (why != not_asked) say(set.self, r ? "a copy is asked for, since the disk takes it now" : std::format("no copy is asked for now: {}", why));
    not_asked = std::move(why);
    for_entries = lacks;
    return bool(r);
}

// Files as large as they were when one came last. What is not known is found out when the next one begins to come.
Expected<void> Copies::Impl::disk_takes(const std::vector<uint32_t>& these)
{
    uint64_t bytes = 0;
    for (const uint32_t oid: these) bytes += asking.of(oid).size;
    const auto takes = [&]() -> Expected<void> {
        if (set.can_take) return set.can_take(bytes);
        LOGOS_TRY_VOID(store::probe_disk(state_path));
        std::error_code ec;
        const auto room = fs::space(set.directory, ec);
        if (ec) return make_error(ErrorCode::IO, "{}: {}", set.directory, ec.message());
        if (room.available < bytes + (uint64_t(16) << 20)) {
            return make_error(ErrorCode::OUT_OF_SPACE, "there is no room for it: {} MB are wanted, and {} MB are free", (bytes >> 20) + 16, room.available >> 20);
        }
        return {};
    };
    auto r = takes();
    if (r || !set.makes_room || sqlstate(r.error()) != "53100") return r;
    bool more = false;
    for (const uint32_t oid: these) {
        if (!std::exchange(asking.of(oid).useless, false)) continue;
        say(set.self, std::format("the damaged file of {} makes room for a copy", called(oid)));
        set.makes_room(oid);
        more = true;
    }
    if (more) return takes();
    return r;
}

Expected<void> Copies::Impl::has_room(const Kept& state)
{
    std::vector<uint32_t> these;
    for (const auto& [oid, d]: state.databases) {
        if (!d.file) continue;
        asking.of(oid).size = *d.file;
        these.push_back(oid);
    }
    return disk_takes(these);
}

void Copies::Impl::took(const Kept& state, const Expected<void>& r)
{
    const auto now = Clock::now();
    auto these = lost();
    if (for_entries) these.push_back(Asking::Entries);
    if (r) {
        for (const auto& [oid, d]: state.databases) if (d.file && !std::ranges::contains(these, oid)) these.push_back(oid);
    }
    for (const uint32_t oid: these) {
        asking.tried(oid, bool(r), pauses(), now);
        if (r) held.erase(oid);
    }
    if (!r) say(set.self, std::format("the state of another server can't be taken: {}", to_string(r.error())));
}

// Of a server that asks: the databases that are sound, and from which entry on they need them.
Kept Copies::Impl::what_is_here()
{
    Kept k;
    k.server = set.self;
    k.begins = kept.begins;
    k.state.index = std::min(group->confirmed(), looked - given);
    for (const auto& [oid, d]: databases) {
        if (!d.stopped.empty() || d.replace) continue;          // also a sick one: what it lacks may be gone with the next answer
        k.state.index = std::min(k.state.index, d.needs());
        const std::lock_guard guard(d.to->lock);
        k.databases[oid].on_disk = d.to->doubt.value_or(d.on_disk);
    }
    return k;
}

void Copies::Impl::begin_taking()
{
    taking = true;
    unknown("this server takes the state of another one");
    for (auto& [oid, d]: databases) {
        if (d.led) d.lose();
    }
    group.reset();
    own.clear();
    open_bytes = 0;
    say(set.self, std::format("the state of another server came, up to entry {}", states.came.state.index));
    if (auto a = std::exchange(kept_answer, std::nullopt)) a->set_value(not_kept());
    if (!given) offer_state();          // else when the statement has ended
}

void Copies::Impl::offer_state()
{
    Given g;
    g.state = true;
    g.entry = states.came.state.index;
    // With the system database all others are opened again, since their sessions have it.
    const auto system = states.came.databases.find(SystemDatabase);
    const bool all = system != states.came.databases.end() && system->second.file;
    for (const auto& [oid, d]: databases) {
        const auto now = states.came.databases.find(oid);
        if (!all && now != states.came.databases.end() && !now->second.file && now->second.name == names[oid]) g.stays.insert(oid);
    }
    for (const auto& [oid, d]: states.came.databases) {
        if (!g.stays.contains(oid)) g.serves[oid] = d.name;
    }
    to_be_done(std::move(g));
}

// The files are in their places, or not: then the group stays closed here, and the next start goes on with it.
void Copies::Impl::take_state(Done& d)
{
    auto now = d.failed.empty() ? read_kept(state_path) : std::optional<Kept>{};
    if (!now || !*now) {
        trouble = !d.failed.empty() ? d.failed : now ? "the state's file is gone" : to_string(now.error());
        say(set.self, std::format("the state that came can't be taken before the next start: {}", trouble));
        try_at = Clock::time_point::max();
        d.answer.set_value(Expected<void>{});
        return;
    }
    const bool first = std::exchange(kept, std::move(**now)).begins;
    std::map<uint32_t, Feed> old = std::exchange(databases, {});
    const std::map<uint32_t, Copy*> made(d.made.begin(), d.made.end());
    names.clear();
    for (const auto& [oid, k]: kept.databases) {
        names[oid] = k.name;
        Feed& f = databases[oid];
        const auto was = old.find(oid);
        if (const auto it = made.find(oid); it != made.end()) {
            auto& i = CopyAccess::of(*it->second);
            f.to = i.to;
            f.has({}, i.place);
        }
        else if (was != old.end() && d.what.stays.contains(oid) && was->second.stopped.empty()) {
            f.to = was->second.to;
            f.on_disk = was->second.on_disk;
            f.seen = was->second.seen;
            if (const auto it = states.came.databases.find(oid); it != states.came.databases.end() && it->second.same) (void)f.to->give({.kind = Event::Kind::CONFIRMED});
        }
        else {
            f.to = channel_for();
            f.stopped = "its file did not come";
        }
        f.cursor = kept.state.index;
    }
    looked = kept.state.index;
    statements_done = kept.done;
    last_oid = kept.last_oid;
    if ((first || kept.servers_at > servers_at) && !kept.servers.all.empty() && set.follows) servers_are(kept.servers, kept.servers_at);
    given = taking = false;
    leader.clear();
    try_at = Clock::now();
    trouble.clear();
    d.answer.set_value(Expected<void>{});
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
        auto made = add(KIND_PIECES, entry);
        if (!made) return std::unexpected(std::move(made.error()));
        keep_own(*made, Own{std::move(heads), entry.size()});
    }
    return {};
}

void Copies::Impl::tell_leader()
{
    std::string name;
    if (const uint64_t id = group ? group->leader() : 0; id && id != set.self) {
        name = server_name(id);
    }
    if (name == leader) return;
    leader = name;
    for (auto& [oid, d]: databases) (void)d.to->give({.kind = Event::Kind::LEADER, .text = name});
}

// The state's file, if there is something new.
Expected<void> Copies::Impl::keep(bool now)
{
    if (!now && !kept_answer && Clock::now() < state_at) return {};
    state_at = Clock::now() + set.state_every;
    Kept k;
    k.server = set.self;
    k.done = statements_done;
    k.last_oid = last_oid;
    k.begins = kept.begins;
    if (!k.begins) {
        k.servers = without_moves;
        k.servers_at = servers_at;
        k.moves = moves;
    }
    k.taken = kept.taken && group->end() - 1 < kept.state.index;
    uint64_t index = std::min(group->confirmed(), looked - given);     // a statement that is not done comes again
    for (const auto& [oid, d]: databases) {
        if (d.sick() && !group->only_voter() && d.needs() + 1 < group->keeps_from()) {
            say(set.self, std::format("{} lacks more than the log is to keep, and is asked of the server that leads: {}", called(oid), d.stopped));
            d.to->sick = false;
        }
        // The next start opens a sick one as any other.
        const bool on = d.stopped.empty() || d.sick();
        if (on) index = std::min(index, d.needs());
        k.databases[oid] = {d.on_disk, on ? std::string() : d.stopped, names[oid]};
    }
    if (index <= kept.state.index) k.state = kept.state;
    else {
        LOGOS_TRY(k.state, group->state_at(index));
    }
    if (to_text(k) != to_text(kept)) {
        LOGOS_TRY_VOID(write_kept(state_path, k));
        kept = std::move(k);
        group->point(kept.state);
    }
    if (auto a = std::exchange(kept_answer, std::nullopt)) a->set_value(Expected<void>{});
    return {};
}

void Copies::Impl::broken(const Error& why)
{
    trouble = to_string(why);
    // A disk that is bad says so each second.
    const auto now = Clock::now();
    if (!broken_from) broken_from = now;
    if (trouble != said || now - said_at > std::chrono::minutes(1)) {
        say(set.self, std::format("the group is to be opened again: {}", trouble));
        said = trouble;
        said_at = now;
    }
    close_group(trouble);
    try_at = now + std::chrono::seconds(1);
}

void Copies::Impl::close_group(std::string_view why)
{
    for (auto& [oid, d]: databases) {
        if (d.led) d.lose();
    }
    unknown(why);
    group.reset();
    own.clear();
    open_bytes = 0;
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
        if (group->replaced()) {
            begin_taking();
            return {};
        }
    }
    if (group->had_vote() && in_vain.empty()) {
        in_vain = std::format("server {} has had a vote in the group, as {} says, so an empty directory can't take its place: another number is to, by "
                              "msql_group_replace({}, ..) on the server that leads", set.self, server_name(group->had_vote()), set.self);
        say(set.self, in_vain);
    }
    bounds.take();
    if (tick) {
        LOGOS_TRY_VOID(group->tick());
        states.tidy();
    }
    if (group->term() != own_term || !group->leads()) {
        own.clear();
        open_bytes = 0;
        own_term = 0;
    }
    if (group->confirmed() > *confirmed) *confirmed = group->confirmed();       // before a database is told
    LOGOS_TRY_VOID(statements());
    if (!removed.empty()) return {};
    bool sound = true, lost = false;
    for (auto& [oid, d]: databases) {
        if (const auto why = d.look(); !why.empty() && d.led) return make_error(ErrorCode::CONFLICT, "this server gives up the lead: {}", why);
        if (!set.heals) d.to->sick = false;
    }
    compare();
    if (tick) {
        LOGOS_TRY_VOID(mind_damage());
        LOGOS_TRY_VOID(mind_servers());
    }
    sound = !(lost = kept.begins);
    for (const auto& [oid, d]: databases) {
        sound &= d.stopped.empty() && !d.replace;
        lost |= d.lost();
    }
    // Alone in the group it goes on with the others, since nobody else can lead.
    if (!sound && (!yields || asks_state != lost) && !group->only_voter()) {
        yields = true;
        asks_state = lost;
        group->want_state((set.asks || kept.begins) && lost);        // it is a leader till others have its entries, if at all, and Group::leads() is false
    }
    // What had stopped is there no more. Who has given up to lead may do so again only when the group is opened again.
    if (sound && yields) {
        close_group("this server opens the group again");
        try_at = Clock::now();
        return {};
    }
    for (auto it = own.lower_bound(open_from); it != own.end() && it->first <= group->confirmed(); ++it) {
        open_bytes -= it->second.bytes;
        open_from = it->first + 1;
    }
    for (auto& [oid, d]: databases) {
        if (d.stopped.empty()) {
            LOGOS_TRY_VOID(d.give(oid, *this, group->leads() ? ~uint64_t{0} : bounds.of(oid)));
        }
    }
    tell_places(tick);
    own.erase(own.begin(), own.upper_bound(std::min(looked, group->confirmed())));     // all that are led here have been told
    tell_leader();
    LOGOS_TRY_VOID(propose());
    return {};
}

void Copies::Impl::compare()
{
    const auto& voters = group->members().voters;
    std::set<uint64_t> others;
    for (const auto& [id, at]: servers.all) others.insert(id);
    compared.turn({.self = set.self, .voters = {voters.begin(), voters.end()}, .servers = others, .links = set.links.get(), .databases = databases,
                   .called = [this](uint32_t oid) { return called(oid); }, .say = [this](std::string what) { say(set.self, what); }, .again = 50 * set.tick});
}

uint64_t Copies::Impl::listed()
{
    const std::lock_guard guard(statements_lock);
    return unlisted ? std::min(looked, unlisted - 1) : looked;
}

void Copies::Impl::tell_places(bool tick)
{
    const uint64_t most = listed();
    const auto said = group->said();
    if (tick && said.at) {
        saids.push_back({said.entry, said.at});
        if (saids.size() > 600) saids.pop_front();
    }
    for (auto& [oid, d]: databases) {
        if (!d.stopped.empty()) continue;
        if (const uint64_t at = std::min(most, d.shown()); at > d.to->place) d.to->place = at;
        if (d.to->place >= said.entry && said.at) d.to->fresh = said.at;
        else {
            // While somebody always writes it is always a little behind.
            const auto after = std::ranges::upper_bound(saids, d.to->place.load(), {}, &Said::entry);
            if (after != saids.begin()) d.to->fresh = std::max(d.to->fresh.load(), std::prev(after)->at);
        }
    }
}

void Copies::Impl::show_status()
{
    const std::lock_guard guard(status_lock);
    if (!removed.empty()) {
        status = {.term = status.term, .confirmed = status.confirmed, .last = status.last, .kept = status.kept, .trouble = removed, .waits = {}, .removed = true};
        return;
    }
    const bool no_vote = group && group->members().votes(set.self) && !group->whole();
    status = group ? Status{group->leader(), group->term(), group->confirmed(), group->end() - 1, group->begin(),
                            no_vote ? "entries of the log were lost here: this server has no vote until it has them again" : in_vain,
                            {}, false, led() && !given && under.empty() && looked == group->confirmed()}
                   : Status{0, status.term, status.confirmed, status.last, status.kept, trouble, {}};
    status.begins = kept.begins;
    if (group) {
        status.votes = group->members().voters;
        status.found = group->found().index;
        status.found_term = group->found().term;
        status.waits_for = waits_for;
        status.waits_at = waits_at;
    }
    status.compared = compared.results();
    const auto now = Clock::now();
    for (const uint32_t oid: lost()) {
        status.waits[oid] = {asking.tries(oid, pauses(), now), asking.next(oid, databases.at(oid).to->differs, pauses(), now), not_asked};
    }
}

void Copies::Impl::tell_fresh(bool tick)
{
    Bounds::Shown may;
    const auto may_show = [&] {
        may = {};
        for (const auto& [oid, d]: databases) if (d.stopped.empty()) may.databases[oid] = d.may_show(group->confirmed());
        // The list of databases is seen in each one.
        may.statements = std::max(last_statement, statements_done);
        for (auto& [oid, entry]: may.databases) entry = std::max(entry, may.statements);
        return may;
    };
    const auto answered = fresh_reads.turn({.self = set.self, .leader = group ? group->leader() : 0, .term = group ? group->term() : 0, .confirmed = group ? group->confirmed() : 0,
                      .leads = group && group->leads(), .proof = *proof, .links = set.links.get(), .databases = databases, .may = may_show, .patience = 20 * set.tick, .tick = tick});
    // Else they hear only with the next heartbeat what is confirmed.
    for (const uint64_t to: answered) {
        if (!group) break;
        if (auto r = group->tell(to); !r) broken(r.error());
    }
    if (!group || !group->leads() || !set.links) return bounds.nothing_to_tell();
    Bounds::Shown now{listed(), {}};
    for (const auto& [oid, d]: databases) if (d.stopped.empty()) now.databases[oid] = std::min(now.statements, d.shown());
    std::set<uint64_t> others;
    for (const auto& [id, at]: servers.all) others.insert(id);
    bounds.tell(*set.links, set.self, others, now, answered, may, tick);
}

// Of a server that leads: who lacks least of those that could, and one that is to leave the group only if there is no other. 0: nobody.
uint64_t Copies::Impl::heir()
{
    uint64_t to = 0;
    std::pair<bool, uint64_t> least{true, ~uint64_t{0}};
    for (const auto& [id, at]: servers.all) {
        const auto lacks = id == set.self ? std::nullopt : group->lacks(id, false);
        if (lacks && std::pair(at.goes, *lacks) < least) to = id, least = {at.goes, *lacks};
    }
    return to;
}

// A database with a bad block goes on till its copy is here (docs/self-healing-design.md, 6). First another server is to lead, if one can. With each tick.
Expected<void> Copies::Impl::mind_damage()
{
    const uint64_t leader = group->leader();
    alone = leader && leader != set.self ? 0 : alone + 1;
    // Nobody gives the copy, and nobody but this server may be there to lead.
    if (alone > 30) for (auto& [oid, d]: databases) d.replace = false;
    if (!set.asks || group->only_voter()) return {};
    for (auto& [oid, d]: databases) {
        if (d.damaged.empty() || !d.stopped.empty() || d.replace) continue;
        if (group->leads()) {
            if (group->hands_to() || Clock::now() < hands_at) return {};
            const uint64_t to = heir();
            std::string why = std::format("{} has a damaged block, and {}: {}", called(oid), to ? std::format("server {} is to lead", to) : "this server leads on, since no other one can",
                                          d.damaged);
            if (to || why != stays) say(set.self, why);
            stays = std::move(why);
            if (!to) return {};
            hands_at = Clock::now() + 100 * set.tick;
            return group->hand_over(to);
        }
        if (alone || asking.next(oid, false, pauses(), Clock::now()) > Clock::now()) continue;
        d.replace = true;
        say(set.self, std::format("{} has a damaged block, and is asked of the server that leads: {}", called(oid), d.damaged));
    }
    return {};
}

// Another server is to lead, and this one goes when it does: the others need not find out that it is gone.
void Copies::Impl::leave()
{
    const auto till = Clock::now() + set.leave;
    auto next = Clock::now() + set.tick;
    while (group && group->leads() && !group->only_voter() && Clock::now() < till) {
        if (!group->hands_to()) {
            const uint64_t to = heir();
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
        take_again();
        if (const uint64_t by = removed_by; by && removed.empty()) go(by);
        if (taking) take_done();
        if (!removed.empty()) tell_removed();
        if (!group && !taking && removed.empty()) {
            if (Clock::now() >= try_at) {
                if (auto r = open_group(false); !r) broken(r.error());
                else {
                    trouble.clear();
                    if (broken_from) say(set.self, std::format("the group is open again after {:.1f} s", std::chrono::duration<double>(Clock::now() - *broken_from).count()));
                    broken_from.reset();
                }
            }
        }
        const bool tick = Clock::now() >= next;
        if (tick) next = Clock::now() + set.tick;
        if (group) {
            auto r = step(tick);
            if (!removed.empty()) continue;
            if (r && group) r = keep(false);
            if (!r) broken(r.error());
        }
        if (!group) tell_leader();
        tell_fresh(tick);
        show_status();
        bell->wait_until(std::min({next, group || taking || !removed.empty() ? next : try_at, fresh_reads.soonest(), bounds.soonest()}));
    }
    unknown("the server stops");
    if (aborts || !group) return;
    leave();
    if (!group) return;
    for (auto& [oid, d]: databases) (void)d.look();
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
        if (m.kept.removed) return was_removed_from(m.set.self);
    }
    else if (m.set.joins) {
        if (!m.set.follows || !m.set.links) return make_error(ErrorCode::INVALID_ARGUMENT, "a server that joins a group has to follow its list of servers");
        m.kept.begins = true;
    }
    m.begin_servers();
    const auto& all = m.servers.all;
    for (const auto& [id, at]: all) if (at.host.empty()) return make_error(ErrorCode::INVALID_ARGUMENT, "server {} has no address", id);
    if (!m.set.self || !all.contains(m.set.self)) return make_error(ErrorCode::INVALID_ARGUMENT, "server {} is not one of its group's", m.set.self);
    if (m.set.alone && (m.fresh || m.kept.begins)) return make_error(ErrorCode::INVALID_ARGUMENT, "this server has nothing of a group that it could give up");
    if (all.size() > 1 && !m.set.links && !m.set.alone) return make_error(ErrorCode::INVALID_ARGUMENT, "a group of {} servers needs links", all.size());
    return c;
}

Expected<std::shared_ptr<Copy>> Copies::attach(uint32_t oid, const memoria::sql::Database& session, Copy::Hooks hooks, const std::string& name)
{
    Impl& m = *impl_;
    if (m.thread.joinable() || m.attached.contains(oid)) return make_error(ErrorCode::CONFLICT, "database {} can't be added to the group now", oid);
    auto c = CopyAccess::make(oid, session, m.channel_for(), std::move(hooks), m.set.piece_bytes, m.set.point_every, m.set.disk_every);
    auto& i = CopyAccess::of(*c);
    if (i.st().copy_role() == CopyRole::alone) return make_error(ErrorCode::INVALID_ARGUMENT, "database {} is not opened by Copies::open_database()", oid);
    const SWMRPlace place = i.st().last_place();
    if (m.kept.begins) return make_error(ErrorCode::INVALID_ARGUMENT, "server {} gets its databases from its group, and can't bring database {}", m.set.self, oid);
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
    if (i.st().doubt()) i.to->doubt = place;
    m.names[oid] = name.empty() ? m.kept.databases[oid].name : name;
    m.attached.emplace(oid, i.to);
    return c;
}

Expected<std::shared_ptr<Copy>> Copies::attach_new(uint32_t oid, const memoria::sql::Database& session, Copy::Hooks hooks)
{
    Impl& m = *impl_;
    auto c = CopyAccess::make(oid, session, m.channel_for(), std::move(hooks), m.set.piece_bytes, m.set.point_every, m.set.disk_every);
    auto& i = CopyAccess::of(*c);
    if (i.st().copy_role() == CopyRole::alone) return make_error(ErrorCode::INVALID_ARGUMENT, "database {} is not opened by Copies::open_database()", oid);
    // It was made of what is confirmed, or closed when all of it was.
    if (i.st().doubt()) {
        LOGOS_TRY_VOID(i.st().settle_doubt(true));
    }
    i.place = i.st().last_place();
    return c;
}

namespace {
// Of a fiber: what the group's thread will say.
Expected<void> answer_of(fibers::future<Expected<void>> f)
{
    StackSuspend suspend;
    LOGOS_TRY(auto r, f.get());
    return r;
}

}

Expected<std::shared_ptr<Copy>> Copies::attach_again(uint32_t oid, const memoria::sql::Database& session, Copy::Hooks hooks)
{
    Impl& m = *impl_;
    auto c = CopyAccess::make(oid, session, m.channel_for(), std::move(hooks), m.set.piece_bytes, m.set.point_every, m.set.disk_every);
    auto& i = CopyAccess::of(*c);
    if (i.st().copy_role() == CopyRole::alone) return make_error(ErrorCode::INVALID_ARGUMENT, "database {} is not opened by Copies::open_database()", oid);
    i.place = i.st().last_place();
    if (i.st().doubt()) i.to->doubt = i.place;
    return c;
}

Expected<void> Copies::opened_again(uint32_t oid, const std::shared_ptr<Copy>& part)
{
    Impl& m = *impl_;
    Impl::Again a{oid, part.get(), {}, {}, false};
    auto later = a.answer.get_future();
    {
        const std::lock_guard guard(m.statements_lock);
        if (m.nobody) return sql_error("57P01", "the server stops");
        m.again.push_back(std::move(a));
    }
    m.bell->ring();
    return answer_of(std::move(later));
}

void Copies::give_up(uint32_t oid, const std::string& why, bool useless)
{
    Impl& m = *impl_;
    {
        const std::lock_guard guard(m.statements_lock);
        if (m.nobody) return;
        m.again.push_back({oid, nullptr, why.empty() ? "unknown" : why, {}, useless});
    }
    m.bell->ring();
}

std::optional<std::map<uint32_t, std::string>> Copies::databases() const
{
    if (impl_->fresh && !impl_->kept.begins) return std::nullopt;
    std::map<uint32_t, std::string> r;
    for (const auto& [oid, d]: impl_->kept.databases) r.emplace(oid, d.name);
    return r;
}

Expected<void> Copies::confirm(const DatabaseStatement& statement)
{
    Impl& m = *impl_;
    Impl::Asked a{statement, {}, {}};
    auto later = a.answer.get_future();
    {
        const std::lock_guard guard(m.statements_lock);
        if (m.no_statements || m.nobody) return sql_error("57P01", "the server stops");
        m.asked.push_back(std::move(a));
    }
    m.bell->ring();
    return answer_of(std::move(later));
}

GroupServers Copies::servers() const
{
    const std::lock_guard guard(impl_->status_lock);
    return impl_->servers_told;
}

Expected<uint64_t> Copies::change_servers(const ServersChange& change)
{
    Impl& m = *impl_;
    Impl::Asked a{.statement = {}, .answer = {}, .servers = change, .number = std::make_shared<uint64_t>()};
    const auto number = a.number;
    auto later = a.answer.get_future();
    {
        const std::lock_guard guard(m.statements_lock);
        if (m.no_statements || m.nobody) return sql_error("57P01", "the server stops");
        m.asked.push_back(std::move(a));
    }
    m.bell->ring();
    LOGOS_TRY_VOID(answer_of(std::move(later)));
    return *number;
}

void Copies::was_removed(uint64_t by)
{
    impl_->removed_by = by;
    impl_->bell->ring();
}

Expected<bool> Copies::fresh(std::vector<uint32_t> of, std::chrono::steady_clock::time_point until, std::function<bool ()> gives_up)
{
    return impl_->fresh_reads.wait(*impl_->bell, std::move(of), until, std::move(gives_up));
}

bool Copies::takes_state() const noexcept { return impl_->taking; }

std::optional<Copies::Given> Copies::next()
{
    Impl& m = *impl_;
    for (;;) {
        fibers::future<void> later;
        {
            const std::lock_guard guard(m.statements_lock);
            if (m.no_statements) return std::nullopt;
            if (m.to_do) return std::exchange(m.to_do, std::nullopt);
            // Whoever asks for the next one has served what the last one was about.
            if (std::exchange(m.unlisted, 0)) m.bell->ring();
            m.waits.emplace();
            later = m.waits->get_future();
        }
        (void)later.get();
    }
}

bool Copies::done(const Given& what, Made made, const std::string& failed)
{
    Impl& m = *impl_;
    Impl::Done d{what, {}, failed, {}};
    for (const auto& [oid, c]: made) d.made.emplace_back(oid, c.get());
    auto later = d.answer.get_future();
    {
        const std::lock_guard guard(m.statements_lock);
        if (m.nobody) return false;
        m.was_done = std::move(d);
    }
    m.bell->ring();
    return bool(answer_of(std::move(later)));
}

void Copies::end_statements()
{
    Impl& m = *impl_;
    std::optional<fibers::promise<void>> wake;
    std::deque<Impl::Asked> asked;
    {
        const std::lock_guard guard(m.statements_lock);
        m.no_statements = true;
        wake = std::exchange(m.waits, std::nullopt);
        asked = std::exchange(m.asked, {});
    }
    if (wake) wake->set_value();
    for (auto& a: asked) a.answer.set_value(sql_error("57P01", "the server stops"));
}

Expected<void> Copies::put_incoming(const std::string& directory, const std::function<std::string (uint32_t, const std::string&)>& path)
{
    const fs::path from = incoming(directory);
    const std::string state = (fs::path(directory) / "group.state").string();
    const auto file = [&](uint32_t oid) { return from / std::format("{}.mdb", oid); };
    std::error_code ec;
    LOGOS_TRY(auto list, read_kept((from / "list").string()));
    if (!list) {
        // One that did not come as a whole.
        if (!fs::exists(from, ec) && !ec) return {};
        fs::remove_all(from, ec);
        return sync_directory(directory);           // the list may have been removed by a try before this one
    }
    std::set<std::string> directories{directory};
    const auto flushed = [&]() -> Expected<void> {
        for (const auto& d: directories) { LOGOS_TRY_VOID(sync_directory(d)); }
        return sync_directory(from.string());
    };
    const auto moved = [&](const fs::path& a, const fs::path& b) -> Expected<void> {
        fs::rename(a, b, ec);
        if (ec) return make_error(ErrorCode::IO, "can't rename {} to {}: {}", a.string(), b.string(), ec.message());
        for (const auto& x: {a, b}) directories.insert(x.parent_path().string());
        return {};
    };
    const auto removed = [&](const std::string& p) -> Expected<void> {
        fs::remove(p, ec);
        if (ec) return make_error(ErrorCode::IO, "can't remove {}: {}", p, ec.message());
        return {};
    };
    // First whatever has another name now is out of the way, as if it had come too. A name may be another database's before it is this one's.
    if (!fs::exists(from / "aside", ec)) {
        LOGOS_TRY(const auto had, read_kept(state));
        if (had && had->removed) return was_removed_from(had->server);
        if (had) {
            for (const auto& [oid, d]: had->databases) {
                const auto now = list->databases.find(oid);
                const std::string old = path(oid, d.name);
                if (now != list->databases.end() && (now->second.file || now->second.name == d.name)) {
                    if (now->second.name != d.name) { LOGOS_TRY_VOID(removed(old)); }
                    continue;
                }
                if (now == list->databases.end()) { LOGOS_TRY_VOID(removed(old)); }
                else if (fs::exists(old, ec)) { LOGOS_TRY_VOID(moved(old, file(oid))); }
                directories.insert(fs::path(old).parent_path().string());
            }
        }
        LOGOS_TRY_VOID(flushed());
        LOGOS_TRY_VOID(write_text((from / "aside").string(), "\n"));
    }
    for (const auto& [oid, d]: list->databases) {
        if (fs::exists(file(oid), ec)) { LOGOS_TRY_VOID(moved(file(oid), path(oid, d.name))); }
    }
    LOGOS_TRY_VOID(flushed());
    for (auto& [oid, d]: list->databases) {
        d.file.reset();
        d.same = false;
    }
    LOGOS_TRY_VOID(write_kept(state, *list));
    LOGOS_TRY_VOID(removed((from / "list").string()));         // else the next start would go back to this state
    LOGOS_TRY_VOID(sync_directory(from.string()));
    fs::remove_all(from, ec);
    return {};
}

Expected<void> Copies::start()
{
    Impl& m = *impl_;
    if (m.thread.joinable()) return make_error(ErrorCode::CONFLICT, "the group has started already");
    for (const auto& [oid, c]: m.attached) m.databases[oid].to = c;
    for (auto& [oid, d]: m.kept.databases) {
        if (m.attached.contains(oid)) continue;
        // Its file went with a DROP that comes again, or was lost.
        if (d.stopped.empty()) d.stopped = "its file is not there";
        m.databases[oid].to = m.channel_for();
        m.names[oid] = d.name;
    }
    if (!m.kept.databases.empty()) m.kept.last_oid = std::max(m.kept.last_oid, m.kept.databases.rbegin()->first);
    m.last_oid = m.kept.last_oid;
    if (m.set.follows) m.set.follows(m.servers);
    // The group is of the thread that opened it.
    std::promise<Expected<void>> began;
    m.thread = std::thread([&m, &began] {
        auto r = m.begin();
        const bool runs = bool(r);
        began.set_value(std::move(r));
        if (runs) m.run();
        m.group.reset();
        m.no_answers();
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
        }, [&m](uint64_t from, uint64_t, std::vector<uint8_t> note) {
            if (!m.bounds.heard(note) && !m.compared.heard(from, note)) m.fresh_reads.heard(from, note);
            m.bell->ring();
        }));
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

uint32_t Copies::last_oid() const noexcept { return impl_->last_oid; }

Copies::Status Copies::status() const
{
    const std::lock_guard guard(impl_->status_lock);
    return impl_->status;
}

}   // namespace memoria::sql
