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

// A group of one server (memoria/replication/group.hpp) under power cuts.

#include <memoria/replication/group.hpp>

#include <memoria/core/error_adapters.hpp>
#include <memoria/introspect/store/registry.hpp>

#include "message_limit.hpp"
#include "power_cut_disk.hpp"
#include "seeds.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <map>
#include <algorithm>
#include <random>
#include <vector>

using namespace memoria;
using namespace memoria::replication;
using test::Disk;
using test::DiskDevice;
using test::Raw;

namespace {

using Octets = std::vector<uint8_t>;

constexpr uint64_t MB = 1ull << 20;
const Group::Settings SETTINGS{1, 8};

std::unique_ptr<Group> open(Disk& disk, bool fresh, const State& state)
{
    introspect::store::init_memoria();
    return value_or_throw(Group::open(std::make_unique<DiskDevice>(disk), fresh, state, SETTINGS));
}

struct Flushes {
    explicit Flushes(bool one) { ::setenv("MEMORIA_SWMR_SINGLE_FLUSH", one ? "1" : "0", 1); }
    ~Flushes() { ::unsetenv("MEMORIA_SWMR_SINGLE_FLUSH"); }
};

// What the state has, and its last two points, as its store keeps them.
struct Store {
    std::vector<std::pair<uint8_t, Octets>> had;
    struct Point { State state; size_t had; };
    std::vector<Point> points;
};

}

// After any cut the entries that were confirmed are there, each once and in
// their order, for a state at its last point or at the one before.
TEST_CASE("group: a cut at every operation", "[replication]")
{
    size_t cuts = 0, before = 0, lost = 0, dropped = 0;
    for (const uint64_t seed: seeds(24))
    {
        const Flushes flushes(seed % 4 != 0);
        std::vector<std::pair<uint8_t, Octets>> confirmed;       // by all the openings
        std::optional<std::pair<uint8_t, Octets>> under_way;
        std::mt19937_64 rnd(seed);
        Store st;
        st.points = {{Group::first_state(SETTINGS), 0}};
        auto disk = std::make_unique<Disk>(Raw(4 * MB, 0));
        { open(*disk, true, st.points.back().state); }
        for (int opening = 0; opening < 30; opening++)
        {
            INFO("seed " << seed << ", opening " << opening);
            if (rnd() % 8) disk->cut_at = disk->operations + 1 + rnd() % 60;
            try {
                // The store may have lost its last point.
                if (st.points.size() > 1 && rnd() % 3 == 0) {
                    st.points.pop_back();
                    before++;
                }
                st.had.resize(st.points.back().had);
                auto g = open(*disk, false, st.points.back().state);
                lost += !g->loss().empty();
                while (true) {
                    const auto ahead = value_or_throw(g->peek());
                    std::optional<std::pair<uint8_t, Octets>> sees;
                    if (ahead) sees.emplace(ahead->kind, Octets(ahead->bytes.begin(), ahead->bytes.end()));
                    const auto e = value_or_throw(g->next());
                    REQUIRE(bool(e) == sees.has_value());
                    if (!e) break;
                    st.had.emplace_back(e->kind, Octets(e->bytes.begin(), e->bytes.end()));
                    REQUIRE(st.had.back() == *sees);
                    CHECK(g->state().index == e->index);
                }
                if (under_way && st.had.size() == confirmed.size() + 1) confirmed.push_back(*under_way);
                under_way.reset();
                REQUIRE(st.had == confirmed);
                for (uint64_t n = rnd() % 20; n; n--)
                {
                    Octets bytes(rnd() % 3 ? rnd() % 200 : rnd() % 9000);
                    for (auto& b: bytes) b = uint8_t(rnd());
                    under_way.emplace(uint8_t(rnd() % 3), bytes);
                    const uint64_t begin = g->begin();
                    value_or_throw(g->add(under_way->first, bytes));
                    dropped += g->begin() > begin;
                    st.had.push_back(*under_way);
                    confirmed.push_back(*under_way);
                    under_way.reset();
                    if (rnd() % 5 == 0) {
                        const State s = g->state();
                        if (s.index > st.points.back().state.index) st.points.push_back({s, st.had.size()});
                        if (st.points.size() > 2) st.points.erase(st.points.begin());
                        g->point(s);
                    }
                }
            }
            catch (const std::exception& e) {
                INFO(e.what());
                REQUIRE(disk->cut);
            }
            if (disk->cut) {
                cuts++;
                std::vector<char> kept(disk->pending.size());
                for (char& f: kept) f = rnd() % 3 != 0;
                disk = std::make_unique<Disk>(disk->after(kept));
            }
            else {
                disk->cut_at = 0;
            }
        }
    }
    if (std::getenv("MEMORIA_TEST_SEED")) return;
    CAPTURE(cuts, before, lost, dropped);
    CHECK(cuts > 200);
    CHECK(before > 50);
    CHECK(lost > 20);
    CHECK(dropped > 50);
}

TEST_CASE("group: what is refused", "[replication]")
{
    Disk disk(Raw(4 * MB, 0));
    const State first = Group::first_state(SETTINGS);
    const Octets one{1, 2, 3};
    {
        auto g = open(disk, true, first);
        CHECK(has_error_code(g->add(KIND_BEGIN, one).error(), ErrorCode::INVALID_ARGUMENT));
        value_or_throw(g->add(1, one));
        disk.cut_at = disk.operations + 1;
        CHECK_FALSE(g->add(1, one));
        // The entry may be on the disk, and is not confirmed. The disk works
        // again, and the group writes nothing more.
        disk.go_on();
        const uint64_t operations = disk.operations;
        CHECK_FALSE(value_or_throw(g->peek()));
        CHECK_FALSE(value_or_throw(g->next()));
        CHECK(has_error_code(g->add(1, one).error(), ErrorCode::CONFLICT));
        CHECK(disk.operations == operations);
    }
    auto g = open(disk, false, first);
    const auto early = g->add(1, one);          // before what the state lacks
    REQUIRE_FALSE(early);
    CHECK(has_error_code(early.error(), ErrorCode::INVALID_ARGUMENT));
    CHECK(value_or_throw(g->next())->bytes.size() == 3);
}

// An error that leaves the log's store as it was.
TEST_CASE("group: no room for an entry", "[replication]")
{
    Disk disk(Raw(4 * MB, 0));
    disk.most = 6 * MB;
    const State first = Group::first_state(SETTINGS);
    const Octets one{1, 2, 3};
    uint64_t has = 0;
    {
        auto g = open(disk, true, first);
        has = value_or_throw(g->add(1, one));
        CHECK_FALSE(g->add(1, Octets(8 * MB, 7)));
        CHECK_FALSE(value_or_throw(g->next()));
        CHECK(g->state().index == has);
        const auto after = g->add(1, one);
        REQUIRE_FALSE(after);
        CHECK(has_error_code(after.error(), ErrorCode::CONFLICT));
    }
    auto g = open(disk, false, first);
    CHECK(value_or_throw(g->next())->index == has);
    CHECK_FALSE(value_or_throw(g->next()));
    CHECK(value_or_throw(g->add(2, one)) > has);
}

// The entries after the last point but one stay, also when the last one is
// lost with the store's newest commit.
TEST_CASE("group: what the log keeps", "[replication]")
{
    Disk disk(Raw(4 * MB, 0));
    const Octets one{1, 2, 3};
    std::vector<State> points{Group::first_state(SETTINGS)};
    const auto turn = [&](Group& g) {               // a point, and the entry whose commit drops
        value_or_throw(g.add(1, one));
        points.push_back(g.state());
        g.point(points.back());
        value_or_throw(g.add(1, one));
    };
    const auto keeps_after = [&](size_t back) { return points[points.size() - 1 - back].index + 1; };
    {
        auto g = open(disk, true, points.back());
        const uint64_t begin = g->begin();
        value_or_throw(g->add(1, one));
        CHECK(g->begin() == begin);
        for (int i = 0; i < 5; i++) {
            turn(*g);
            CHECK(g->begin() == keeps_after(1));
        }
        const uint64_t before = g->begin();
        g->point(points.back());                    // the same one once more
        value_or_throw(g->add(1, one));
        CHECK(g->begin() == before);
    }
    points.pop_back();
    auto g = open(disk, false, points.back());
    CHECK(value_or_throw(g->next())->index > points.back().index);
    while (value_or_throw(g->next())) {}
    turn(*g);
    CHECK(g->begin() == keeps_after(1));
    turn(*g);
    CHECK(g->begin() == keeps_after(1));
}

namespace {

struct Three {
    std::vector<std::unique_ptr<Disk>> disks;
    std::vector<std::unique_ptr<Group>> groups;
    std::vector<Message> net;
    test::MessageLimit limit{100'000};
    ServerID deaf{};
    size_t largest{}, messages{};       // of entries: bytes, and how many had any

    explicit Three(uint64_t message_bytes)
    {
        introspect::store::init_memoria();
        for (ServerID id = 1; id <= 3; id++) {
            disks.push_back(std::make_unique<Disk>(Raw(4 * MB, 0)));
            Group::Settings set{.id = id, .cache_mb = 8, .voters = {1, 2, 3}, .send = [this](Message m) { limit.sent(); net.push_back(std::move(m)); }, .message_bytes = message_bytes, .chance = id};
            groups.push_back(value_or_throw(Group::open(std::make_unique<DiskDevice>(*disks.back()), true, Group::first_state(set), set)));
        }
    }
    void deliver()
    {
        while (!net.empty()) {
            Message m = std::move(net.front());
            net.erase(net.begin());
            if (m.to == deaf || m.from == deaf) continue;
            if (m.kind == Message::Kind::ENTRIES && m.count) {
                const auto& list = static_cast<const Entries*>(m.data.get())->list;
                REQUIRE(list.size() == m.count);
                size_t bytes = 0;
                for (const auto& e: list) bytes += e.bytes.size();
                messages++;
                if (m.count > 1) largest = std::max(largest, bytes);
            }
            value_or_throw(groups[m.to - 1]->hear(m));
        }
    }
    void tick(int n)
    {
        for (; n; n--) {
            for (auto& g: groups) value_or_throw(g->tick());
            deliver();
        }
    }
    Group* leader()
    {
        Group* last = nullptr;
        for (auto& g: groups) if (g->leads() && (!last || g->term() > last->term())) last = g.get();
        return last;
    }
    std::vector<Octets> all(Group& g)
    {
        std::vector<Octets> r;
        while (const auto e = value_or_throw(g.next())) r.emplace_back(e->bytes.begin(), e->bytes.end());
        return r;
    }
};

}

// The others are given up: whatever the log says of members, and also if entries were lost here, this server leads at once and has all that its log has.
TEST_CASE("group: one server that gives the others up", "[replication]")
{
    Three t(10'000);
    while (!t.leader()) t.tick(1);
    Group* l = t.leader();
    const ServerID leads = l->leader(), gone = leads % 3 + 1;
    const State before = l->state();
    const auto one = [&](const Octets& bytes) {
        const auto p = value_or_throw(l->propose(1, bytes));
        t.deliver();
        l->has(p);
    };
    const auto add = [&](uint8_t from) {
        for (uint8_t i = 0; i < 10; i++) one({from, i});
    };
    add(1);
    value_or_throw(l->change(Change::REMOVE, gone));
    t.tick(3);
    REQUIRE(l->members().voters.size() == 2);
    add(2);
    const Octets mark(600, 0x5A);           // the last entry, found on the disk by its bytes
    one(mark);
    const uint64_t last = l->end() - 1;
    for (auto& g: t.groups) g.reset();
    for (ServerID id = 1; id <= 3; id++) for (const bool lost: {false, true}) {
        if (lost && id == gone) continue;               // it has no such entry
        INFO("server " << id << ", lost " << lost);
        Raw bytes = t.disks[id - 1]->now;
        size_t damaged = 0;
        for (auto at = bytes.begin(); lost; damaged++) {
            at = std::search(at, bytes.end(), mark.begin(), mark.end());
            if (at == bytes.end()) break;
            *at = 0;
        }
        CHECK((damaged > 0) == lost);
        Disk disk(std::move(bytes));
        const auto opens = [&](bool alone) {
            return Group::open(std::make_unique<DiskDevice>(disk), false, before, {.id = id, .cache_mb = 8, .alone = alone, .chance = id});
        };
        if (!lost) CHECK_FALSE(opens(false));           // it can't write to the others
        for (int again = 0; again < 2; again++) {       // it was killed while it did so
            auto g = value_or_throw(opens(true));
            CHECK(g->loss().empty() == (!lost || again));
            CHECK(g->leads());
            CHECK(g->only_voter());
            if (!again && !lost && id == leads) CHECK(g->found().index == last);
            if (!lost) CHECK(t.all(*g).size() >= size_t(id == gone ? 10 : 21));
            else t.all(*g);
            value_or_throw(g->add(1, Octets{3}));
        }
    }
}

// Whose entries are sent is not asked: those that wait in memory, those that were read from the disk, and those that are a message each.
TEST_CASE("group: three servers, one of them behind", "[replication]")
{
    constexpr uint64_t MOST = 10'000;
    Three t(MOST);
    while (!t.leader()) t.tick(1);
    Group* l = t.leader();
    const ServerID leads = l->leader();
    CHECK_FALSE(value_or_throw(l->peek()));
    std::vector<Octets> made;
    std::mt19937_64 rnd(1);
    const auto add = [&](size_t n) {
        for (; n; n--) {
            Octets one(rnd() % 20 ? rnd() % 1500 : MOST + rnd() % 5000);
            for (auto& b: one) b = uint8_t(rnd());
            const auto p = value_or_throw(l->propose(1, one));
            CHECK(l->fate(p) == Group::Fate::OPEN);
            one.swap(made.emplace_back());                  // what was proposed is not the caller's any more
            t.deliver();
            CHECK(l->fate(p) == Group::Fate::THERE);
            l->has(p);
        }
    };
    add(30);
    t.deaf = leads % 3 + 1;
    add(200);
    CHECK(has_error_code(t.groups[t.deaf - 1]->propose(1, made[0]).error(), ErrorCode::REFUSED));
    // The leader is opened again, so that it reads what the other one lacks.
    const State state = l->state();
    Group::Settings set{.id = leads, .cache_mb = 8, .send = [&](Message m) { t.limit.sent(); t.net.push_back(std::move(m)); }, .message_bytes = MOST, .chance = 77};
    t.groups[leads - 1].reset();
    t.groups[leads - 1] = value_or_throw(Group::open(std::make_unique<DiskDevice>(*t.disks[leads - 1]), false, state, set));
    CHECK_FALSE(t.groups[leads - 1]->leads());
    t.deaf = 0;
    const size_t before = t.messages;
    t.tick(100);
    REQUIRE((l = t.leader()));
    CHECK(t.messages - before > 10);
    CHECK(t.largest <= MOST);
    CHECK(t.largest > MOST / 2);
    CHECK(l->confirmed() >= state.index);
    // The one that was deaf has them all.
    std::vector<Octets> has = t.all(*t.groups[leads % 3]);
    CHECK(has.size() == made.size());
    CHECK((has == made));
    // It leads now, or another one; a turn of an older term does not come back.
    l = t.leader();
    while (value_or_throw(l->next())) {}
    add(3);
}

// A leader that nobody hears makes entries that will never be. It knows that from the first entry of the next one, though its own ones were more.
TEST_CASE("group: what becomes of the entries of a leader that was left alone", "[replication]")
{
    Three t(1 << 20);
    while (!t.leader()) t.tick(1);
    Group* const old = t.leader();
    const Octets one{1, 2, 3};
    const auto sure = value_or_throw(old->propose(1, one));
    t.deliver();
    CHECK(old->fate(sure) == Group::Fate::THERE);
    old->has(sure);
    t.deaf = old->leader();
    std::vector<Group::Proposed> alone;
    for (int i = 0; i < 5; i++) alone.push_back(value_or_throw(old->propose(1, one)));
    t.net.clear();
    Group* now = nullptr;
    while (true) {
        t.tick(1);
        now = t.leader();
        if (now && now != old) break;
    }
    // It looks for its majority every 10 ticks, so it may take itself for the leader a while longer. Nothing is confirmed by it meanwhile.
    for (int i = 0; i < 20 && old->leads(); i++) {
        for (const auto& p: alone) CHECK(old->fate(p) == Group::Fate::OPEN);
        t.tick(1);
    }
    CHECK_FALSE(old->leads());
    for (const auto& p: alone) CHECK(old->fate(p) == Group::Fate::OPEN);
    CHECK(now->end() <= alone.back().index);
    t.deaf = 0;
    for (int i = 0; i < 100 && old->fate(alone.back()) == Group::Fate::OPEN; i++) t.tick(1);
    for (const auto& p: alone) CHECK(old->fate(p) == Group::Fate::GONE);
    CHECK(old->fate(sure) == Group::Fate::THERE);
    CHECK(old->confirmed() < alone.back().index);
}

// A question of a lead that was lost has no answer, though the same server leads again and is sure of that.
TEST_CASE("group: a round of an older lead", "[replication]")
{
    Three t(1 << 20);
    while (!t.leader()) t.tick(1);
    Group* const g = t.leader();
    const ServerID id = g->leader();
    const auto first = value_or_throw(g->ask_round());
    CHECK_FALSE(g->is_there(first));
    t.deliver();
    CHECK(g->is_there(first));
    const auto lost = value_or_throw(g->ask_round());
    t.net.clear();
    t.deaf = id;
    for (int i = 0; i < 1000 && (g->leads() || !t.leader()); i++) t.tick(1);
    REQUIRE((!g->leads() && t.leader()));
    CHECK(has_error_code(g->ask_round().error(), ErrorCode::REFUSED));
    t.deaf = 0;
    for (int i = 0; i < 10'000 && !(g->leads() && t.leader() == g); i++) {
        Group* const l = t.leader();
        t.deaf = i % 100 < 50 && l ? l->leader() : 0;       // whoever leads is cut off, till it is this one's turn
        t.tick(1);
    }
    t.deaf = 0;
    REQUIRE((g->leads() && t.leader() == g));
    Group::Round now = value_or_throw(g->ask_round());
    for (int i = 0; i < 100 && !g->is_there(now); i++) t.tick(1);
    CHECK(g->is_there(now));
    CHECK(now.term > lost.term);
    CHECK_FALSE(g->is_there(lost));
}

// What other threads are told of the lead (memoria/replication/proof.hpp).
TEST_CASE("group: what a server that leads can prove", "[replication]")
{
    using namespace std::chrono_literals;
    constexpr uint64_t MS = 1'000'000;
    introspect::store::init_memoria();
    for (const bool lease: {true, false})
    {
        CAPTURE(lease);
        uint64_t time = 5'000 * MS;
        std::vector<Message> net;
        test::MessageLimit limit{100'000};
        std::vector<std::unique_ptr<Disk>> disks;
        std::vector<std::shared_ptr<Proof>> proofs;
        std::vector<std::unique_ptr<Group>> groups;
        ServerID deaf = 0;
        size_t told = 0;
        const auto settings = [&](ServerID id) {
            Group::Settings set{.id = id, .cache_mb = 8, .voters = {1, 2, 3}, .chance = id};
            set.send = [&, id](Message m) {
                limit.sent();
                if (m.kind == Message::Kind::LEAD_NOW) {
                    // From this moment on another one may lead.
                    told++;
                    CHECK_FALSE(proofs[id - 1]->holds(m.term, time + 1));
                }
                net.push_back(std::move(m));
            };
            if (lease) set.tick = 100ms;
            set.proof = proofs[id - 1];
            return set;
        };
        for (ServerID id = 1; id <= 3; id++) {
            disks.push_back(std::make_unique<Disk>(Raw(4 * MB, 0)));
            proofs.push_back(std::make_shared<Proof>([&time] { return time; }));
            groups.push_back(value_or_throw(Group::open(std::make_unique<DiskDevice>(*disks.back()), true, Group::first_state(settings(id)), settings(id))));
        }
        const auto deliver = [&] {
            while (!net.empty()) {
                const Message m = std::move(net.front());
                net.erase(net.begin());
                if (m.to != deaf && m.from != deaf) value_or_throw(groups[m.to - 1]->hear(m));
            }
        };
        const auto tick = [&](int n) {
            for (; n; n--) {
                time += 100 * MS;
                for (auto& g: groups) value_or_throw(g->tick());
                deliver();
            }
        };
        const auto leader = [&]() -> ServerID {
            for (int n = 0; n < 200; n++) {
                for (ServerID id = 1; id <= 3; id++) if (id != deaf && groups[id - 1]->leads()) return id;
                tick(1);
            }
            FAIL("no leader");
            return 0;
        };
        const ServerID one = leader();
        tick(1);
        Group& l = *groups[one - 1];
        const Proof& p = l.proof();
        CHECK(&p == proofs[one - 1].get());
        const uint64_t term = l.term();
        CHECK(p.holds(term, time));
        CHECK(p.holds(term, time - 300 * MS));
        CHECK_FALSE(p.holds(term - 1, time));
        CHECK_FALSE(p.holds(term + 1, time));
        CHECK_FALSE(proofs[one % 3]->holds(term, 1));
        // What began since the last heartbeat waits for the next one, or not.
        time += 50 * MS;
        CHECK(p.holds(term, time) == lease);
        const uint64_t before = time;
        time += 849 * MS;
        CHECK(p.holds(term, time) == lease);
        time += 1 * MS;
        CHECK_FALSE(p.holds(term, time));
        CHECK(p.holds(term, before) == lease);          // it was good then
        value_or_throw(l.ask_round());
        CHECK_FALSE(p.holds(term, time));
        deliver();
        CHECK(p.holds(term, before));
        CHECK(p.holds(term, time));

        // Nobody hears it.
        deaf = one;
        const uint64_t alone = time;
        const ServerID next = leader();
        CHECK(next != one);
        CHECK(proofs[next - 1]->holds(groups[next - 1]->term(), alone));
        CHECK_FALSE(p.holds(term, time));
        CHECK_FALSE(p.holds(term, alone + 900 * MS));
        while (l.leads()) tick(1);
        CHECK_FALSE(p.holds(term, 1));
        deaf = 0;
        tick(20);

        // The lead is handed over.
        const ServerID now = leader(), to = now % 3 + 1;
        const uint64_t last = groups[now - 1]->term();
        CHECK(proofs[now - 1]->holds(last, time));
        for (int n = 0; n < 50 && !groups[now - 1]->lacks(to, true); n++) tick(1);
        value_or_throw(groups[now - 1]->hand_over(to));
        CHECK(told > 0);
        CHECK_FALSE(proofs[now - 1]->holds(last, time + 1));
        tick(3);
        CHECK(groups[to - 1]->leads());
        CHECK(proofs[to - 1]->holds(last + 1, time));
        CHECK_FALSE(proofs[now - 1]->holds(last, 1));

        // Its state is wrong, or the group is closed.
        const bool closes = lease;
        if (closes) groups[to - 1].reset();
        else groups[to - 1]->want_state(false);
        CHECK_FALSE(proofs[to - 1]->holds(last + 1, 1));
    }
}

// The last entries stay for the others, also when this server's state has them.
TEST_CASE("group: what the log keeps for others", "[replication]")
{
    for (const uint64_t keep: {4, 1000})
    {
        Disk disk(Raw(4 * MB, 0)), second(Raw(4 * MB, 0));
        std::vector<Message> net;
        test::MessageLimit limit{100'000};
        std::vector<std::unique_ptr<Group>> g;
        for (ServerID id = 1; id <= 2; id++) {
            Group::Settings set{.id = id, .cache_mb = 8, .voters = {1, 2}, .send = [&](Message m) { limit.sent(); net.push_back(std::move(m)); }, .keep = keep, .chance = id};
            introspect::store::init_memoria();
            g.push_back(value_or_throw(Group::open(std::make_unique<DiskDevice>(id == 1 ? disk : second), true, Group::first_state(set), set)));
        }
        const auto deliver = [&] { while (!net.empty()) { Message m = std::move(net.front()); net.erase(net.begin()); value_or_throw(g[m.to - 1]->hear(m)); } };
        while (!g[0]->leads() && !g[1]->leads()) for (auto& one: g) { value_or_throw(one->tick()); deliver(); }
        Group& l = g[0]->leads() ? *g[0] : *g[1];
        Group& f = g[0]->leads() ? *g[1] : *g[0];
        for (int i = 0; i < 30; i++) {
            const auto p = value_or_throw(l.propose(1, Octets{1}));
            deliver();
            l.has(p);
            l.point(l.state());
            while (value_or_throw(f.next())) {}
            f.point(f.state());
        }
        for (const Group* one: {&l, &f}) {
            CHECK(one->end() - one->begin() >= std::min<uint64_t>(keep, one->end() - 1));
            CHECK(one->end() - one->begin() <= keep + 2);
        }
    }
}
