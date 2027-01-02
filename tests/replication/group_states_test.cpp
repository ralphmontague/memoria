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

// A state for a server that lacks entries, or whose own one is of no use (docs/shard-copies-design.md, "SC-d in detail").

#include <memoria/replication/group.hpp>

#include <memoria/core/error_adapters.hpp>
#include <memoria/introspect/store/registry.hpp>

#include "message_limit.hpp"
#include "power_cut_disk.hpp"
#include "seeds.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <random>
#include <set>

#include <unistd.h>

using namespace memoria;
using namespace memoria::replication;
using test::Disk;
using test::DiskDevice;
using test::Raw;

namespace {

using Octets = std::vector<uint8_t>;

constexpr uint64_t MB = 1ull << 20, PIECE = 100;

// Its state is all entries one after another.
struct Server final: States {
    struct Point { State state; Octets bytes; bool taken; };

    ServerID id{};
    std::unique_ptr<Disk> disk = std::make_unique<Disk>(Raw(4 * MB, 0));
    std::unique_ptr<Group> g;
    State state;
    Octets bytes;
    bool taken{}, useless{}, no_copy{}, bad_read{}, unsure{};
    std::deque<Point> points;           // the last two
    std::optional<State> coming;
    Octets came;
    size_t begins{}, copies{}, ends{};

    struct All final: Copy {
        Octets bytes;
        size_t at{}, fails{~size_t{0}};
        Expected<Octets> next(size_t most) override
        {
            if (at >= fails) return make_error(ErrorCode::IO, "a read failed");
            const size_t n = std::min(most, bytes.size() - at);
            Octets r(bytes.begin() + ptrdiff_t(at), bytes.begin() + ptrdiff_t(at + n));
            at += n;
            return r;
        }
    };
    Expected<std::unique_ptr<Copy>> copy() override
    {
        REQUIRE_FALSE(useless);
        if (no_copy) return make_error(ErrorCode::IO, "no copy now");
        if (unsure) return nullptr;
        copies++;
        auto c = std::make_unique<All>();
        c->state = state;
        c->bytes = bytes;
        if (bad_read) c->fails = PIECE;
        return c;
    }
    Expected<void> begin(const State& s) override { begins++; coming = s; came.clear(); return {}; }
    Expected<void> add(std::span<const uint8_t> b) override
    {
        REQUIRE(coming);
        REQUIRE_FALSE(b.empty());
        came.insert(came.end(), b.begin(), b.end());
        return {};
    }
    Expected<void> end() override
    {
        REQUIRE(coming);
        ends++;
        points.assign(2, {*coming, came, true});
        coming.reset();
        return {};
    }
};

struct Three {
    std::deque<Server> servers;
    std::deque<Message> net;
    test::MessageLimit limit{100'000};
    std::set<ServerID> deaf;
    std::map<uint64_t, Octets> truth;   // the state after each entry, as the first one had it
    uint64_t keep, chance;
    size_t pieces{}, answers{}, asks{}, lacked{};
    std::map<ServerID, size_t> votes;   // that were asked for
    uint64_t keep_bytes{1 << 30};
    std::function<bool(const Message&)> drops;
    size_t first;                       // the servers that it was made with
    bool nothing{};                     // a server that joins says that it has nothing

    Three(uint64_t keep, uint64_t seed, size_t n = 3): keep(keep), chance(seed * 1000), first(n)
    {
        introspect::store::init_memoria();
        while (servers.size() < n) comes();
    }
    // Those after the first ones join.
    Server& comes()
    {
        Server& s = servers.emplace_back();
        s.id = servers.size();
        s.useless = s.id > first;
        s.points = {{Group::first_state(settings(s)), {}, false}};
        open(s, true);
        return s;
    }
    // Till the leader has made that change and it is confirmed.
    void change(Change what, ServerID id)
    {
        std::string why;
        for (int i = 0; i < 100; i++) {
            Server& l = lead();
            if (const auto st = l.g->change(what, id); st) {
                deliver();
                for (int k = 0; k < 20 && !l.g->changed(); k++) tick();
                CHECK(l.g->changed());
                return;
            }
            else why = st.error().message();
            tick();
        }
        FAIL("no change: " << why);
    }
    Group::Settings settings(Server& s)
    {
        std::vector<ServerID> all;
        for (ServerID id = 1; id <= first; id++) all.push_back(id);
        return {.id = s.id, .cache_mb = 8, .voters = all, .joins = s.id > first, .begins = nothing && s.id > first && s.useless, .send = [this](Message m) {
            limit.sent();
            REQUIRE(m.to != m.from);
            pieces += m.kind == Message::Kind::PIECE;
            votes[m.from] += m.kind == Message::Kind::VOTE;
            asks += m.kind == Message::Kind::PIECE_ANSWER && !m.opening;
            answers += m.kind == Message::Kind::PIECE_ANSWER;
            net.push_back(std::move(m));
        }, .message_bytes = PIECE, .keep = keep, .keep_bytes = keep_bytes, .states = &s, .taken = s.taken, .chance = chance += 2};
    }
    void open(Server& s, bool fresh = false)
    {
        s.g.reset();
        s.state = s.points.back().state;
        s.bytes = s.points.back().bytes;
        s.taken = s.points.back().taken;
        s.coming.reset();
        s.g = value_or_throw(Group::open(std::make_unique<DiskDevice>(*s.disk), fresh, s.state, settings(s)));
        if (s.taken) CHECK(s.g->loss().empty());
        if (s.useless) s.g->want_state(true);
    }
    Server& at(ServerID id) { return servers[id - 1]; }
    // What became known.
    void go_on(Server& s)
    {
        if (s.g->replaced()) {
            lacked += !s.useless;
            s.useless = false;
            open(s);
            seen(s);
        }
        if (s.useless) return;
        while (const auto e = value_or_throw(s.g->next())) {
            s.bytes.insert(s.bytes.end(), e->bytes.begin(), e->bytes.end());
            s.state = s.g->state();
            seen(s);
        }
    }
    void seen(Server& s)
    {
        const auto [it, is_new] = truth.try_emplace(s.state.index, s.bytes);
        INFO("server " << s.id << ", entry " << s.state.index);
        if (!is_new) REQUIRE((it->second == s.bytes));
    }
    void point(Server& s)
    {
        if (s.useless || s.g->state().index == s.points.back().state.index) return;
        s.points.push_back({s.g->state(), s.bytes, false});
        if (s.points.size() > 2) s.points.pop_front();
        s.g->point(s.points.back().state);
    }
    void hear(const Message& m)
    {
        if (deaf.contains(m.to) || deaf.contains(m.from) || (drops && drops(m))) return;
        Server& to = at(m.to);
        value_or_throw(to.g->hear(m));
        if (to.useless) REQUIRE(to.g->leader() != to.id);
        go_on(to);
    }
    void deliver()
    {
        for (size_t n = 0; !net.empty(); n++) {
            REQUIRE(n < 20'000);                       // they answer each other for ever
            const Message m = std::move(net.front());
            net.pop_front();
            hear(m);
        }
    }
    void tick(Server& s)
    {
        value_or_throw(s.g->tick());
        go_on(s);
    }
    void tick(int n = 1)
    {
        for (; n; n--) {
            for (Server& s: servers) tick(s);
            deliver();
        }
    }
    Server* leader()
    {
        Server* l = nullptr;
        for (Server& s: servers) if (s.g->leads() && (!l || s.g->term() > l->g->term())) l = &s;
        return l;
    }
    Server& lead()
    {
        for (int i = 0; i < 1000 && !leader(); i++) tick();
        REQUIRE(leader());
        return *leader();
    }
    void add(Server& l, size_t n, size_t size = 30)
    {
        for (; n; n--) {
            value_or_throw(l.g->propose(1, Octets(size, uint8_t(truth.size() * 7 + n))));
            deliver();
            go_on(l);
            for (Server& s: servers) if (!deaf.contains(s.id)) point(s);
        }
    }
    void make_useless(Server& s)
    {
        s.useless = true;
        s.bytes = {1};
        s.g->want_state(true);
    }
};

// A leader, one that hears nothing for so many entries, and another one.
struct Behind {
    Three t;
    Server& l;
    Server& f;
    explicit Behind(size_t entries, uint64_t keep = 3, size_t size = 30): t(keep, 1), l(t.lead()), f(t.at(l.id % 3 + 1))
    {
        t.add(l, 5);
        t.deaf = {f.id};
        t.add(l, entries, size);
        t.deaf.clear();
        t.net.clear();
        if (entries) REQUIRE(l.g->begin() > f.g->end());
    }
    // Till the first pieces are on their way; the messages that go to `f` stay.
    std::vector<Message> first()
    {
        std::vector<Message> all;
        for (int i = 0; i < 50 && all.empty(); i++) {
            for (Server& s: t.servers) t.tick(s);
            while (!t.net.empty()) {
                const Message m = std::move(t.net.front());
                t.net.pop_front();
                if (m.kind == Message::Kind::PIECE) all.push_back(m);
                else t.hear(m);
            }
        }
        return all;
    }
    std::vector<Message> of(Message::Kind kind)
    {
        std::vector<Message> all;
        std::erase_if(t.net, [&](const Message& m) { if (m.kind != kind) return false; all.push_back(m); return true; });
        return all;
    }
};

}

TEST_CASE("group: a server that lacks entries gets the state", "[replication]")
{
    Behind b(60);
    b.t.tick(30);
    CHECK(b.f.ends == 1);
    CHECK(b.f.begins == 1);
    CHECK(b.f.taken);
    CHECK(b.f.g->loss().empty());
    CHECK((b.f.bytes == b.l.bytes));
    b.t.add(b.l, 3);
    b.t.tick();
    CHECK((b.f.bytes == b.l.bytes));
    b.t.point(b.f);
    CHECK_FALSE(b.f.points.back().taken);
    CHECK(b.l.copies == 1);
    CHECK(b.t.at(b.f.id % 3 + 1).begins == 0);
    // The log begins where the state ended, and what it had before is not there any more.
    CHECK(b.f.g->begin() > b.f.points.front().state.index - 5);
}

// What is sent to it waits for it, as before a shard that is being opened. It asks for votes, which is no answer.
TEST_CASE("group: a server that does not answer gets no state until it does", "[replication]")
{
    Behind b(0, 3);
    std::vector<Message> waits;
    b.t.drops = [&](const Message& m) { if (m.to == b.f.id) waits.push_back(m); return m.to == b.f.id; };
    b.t.tick(20);
    for (int i = 0; i < 400; i++) {
        b.t.add(b.l, 1);
        b.t.tick();
    }
    CHECK(b.t.pieces == 0);
    CHECK(b.l.copies == 0);
    CHECK(b.l.g->begin() + 10 > b.l.g->end());              // nor does the log grow for it
    b.t.drops = nullptr;
    for (const Message& m: waits) b.t.hear(m);
    b.t.tick(30);
    CHECK(b.f.ends == 1);
    CHECK(b.l.copies == 1);
    b.t.add(b.l, 20);
    b.t.tick();
    CHECK((b.f.bytes == b.l.bytes));
    CHECK(b.f.ends == 1);
}

TEST_CASE("group: pieces of a state are eight at a time, and in their order", "[replication]")
{
    Behind b(60);
    std::vector<Message> all = b.first();
    REQUIRE(all.size() == 8);
    for (size_t i = 0; i < 8; i++) {
        CHECK(all[i].round == i + 1);
        CHECK(all[i].opening == all[0].opening);
        CHECK(static_cast<const Entries*>(all[i].data.get())->list.at(0).bytes.size() == PIECE);
        CHECK(all[i].index == b.l.state.index);
    }
    // The second one first: it is of no use yet.
    b.t.hear(all[1]);
    CHECK(b.f.begins == 0);
    auto said = b.of(Message::Kind::PIECE_ANSWER);
    REQUIRE(said.size() == 1);
    CHECK(said[0].round == 0);
    CHECK_FALSE(said[0].yes);
    b.t.hear(all[0]);
    b.t.hear(all[2]);
    b.t.hear(all[0]);                                   // once more
    CHECK(b.f.begins == 1);
    CHECK(b.f.came.size() == PIECE);
    said = b.of(Message::Kind::PIECE_ANSWER);
    REQUIRE(said.size() == 3);
    for (const auto& m: said) CHECK(m.round == 1);
    // One more goes for the one that is there, and none for the same answer again.
    b.t.hear(said[0]);
    auto next = b.of(Message::Kind::PIECE);
    REQUIRE(next.size() == 1);
    CHECK(next[0].round == 9);
    b.t.hear(said[1]);
    CHECK(b.of(Message::Kind::PIECE).empty());
    // What was not answered goes again after ten ticks, not before.
    for (int i = 0; i < 9; i++) value_or_throw(b.l.g->tick());
    CHECK(b.of(Message::Kind::PIECE).empty());
    value_or_throw(b.l.g->tick());
    next = b.of(Message::Kind::PIECE);
    REQUIRE(next.size() == 8);
    CHECK(next[0].round == 2);
    CHECK(next[7].round == 9);
    b.t.net.clear();
    for (const auto& m: next) b.t.hear(m);
    b.t.deliver();
    b.t.tick(20);
    CHECK(b.f.begins == 1);
    CHECK(b.f.ends == 1);
    CHECK((b.f.bytes == b.l.bytes));
}

// The log keeps what comes after the state, till that server has it; but not for ever.
TEST_CASE("group: the log keeps the entries after a state that is on its way", "[replication]")
{
    enum { COMES, SLOWLY, SAID_LATE, THEN_SILENT, SILENT };
    for (const int how: {COMES, SLOWLY, SAID_LATE, THEN_SILENT, SILENT})
    {
        INFO("how " << how);
        const bool comes = how != SILENT;
        Behind b(60);
        const std::vector<Message> all = b.first();
        REQUIRE(all.size() == 8);
        const uint64_t from = all[0].index + 1;
        const auto add = [&](size_t n) { b.t.deaf = {b.f.id}; b.t.add(b.l, n); b.t.deaf.clear(); };
        add(40);
        CHECK(b.l.g->begin() == from);
        if (comes) {
            // The state is there, and the entries are not.
            for (const auto& m: all) b.t.hear(m);
            while (!b.f.ends) {
                const auto more = b.of(Message::Kind::PIECE), said = b.of(Message::Kind::PIECE_ANSWER);
                REQUIRE(more.size() + said.size());
                for (const auto& m: said) b.t.hear(m);
                for (const auto& m: more) b.t.hear(m);
            }
            const auto last = b.of(Message::Kind::PIECE_ANSWER);
            REQUIRE(last.size());
            REQUIRE(last.back().yes);
            if (how == SAID_LATE) {
                b.t.deaf = {b.f.id};
                b.t.tick(95);
                b.t.deaf.clear();
                b.t.hear(last.back());
                b.t.net.clear();
                b.t.deaf = {b.f.id};
                b.t.tick(50);
                add(5);
                CHECK(b.l.g->begin() == from);
            }
            else for (const auto& m: last) b.t.hear(m);
            CHECK(b.f.state.index + 1 == from);
            add(10);
            CHECK(b.l.g->begin() == from);
            if (how == SLOWLY) {
                // It answers, and the entries get lost.
                b.t.drops = [&](const Message& m) { return m.to == b.f.id && m.kind == Message::Kind::ENTRIES && m.count; };
                b.t.tick(150);
                add(10);
                CHECK(b.l.g->begin() == from);
                b.t.drops = {};
            }
            if (how == THEN_SILENT) {
                b.t.deaf = {b.f.id};
                b.t.tick(120);
                b.t.add(b.l, 5);
                CHECK(b.l.g->begin() > from + 30);
                continue;
            }
            b.t.tick(30);
            CHECK(b.l.copies == 1);
            CHECK((b.f.bytes == b.l.bytes));
            b.t.add(b.l, 5);
        }
        else {
            b.t.deaf = {b.f.id};
            b.t.tick(90);
            b.t.add(b.l, 5);
            CHECK(b.l.g->begin() == from);
            b.t.tick(20);
            b.t.add(b.l, 5);
        }
        CHECK(b.l.g->begin() > from + 30);
        b.t.deaf.clear();
        b.t.tick(40);
        CHECK((b.f.bytes == b.l.bytes));
        CHECK(b.l.copies == (comes ? 1 : 2));
    }
}

// When it has all, it is as any other.
TEST_CASE("group: a server that got a state, and all entries, is not waited for", "[replication]")
{
    Behind b(60);
    b.t.tick(30);
    REQUIRE(b.f.ends == 1);
    REQUIRE((b.f.bytes == b.l.bytes));
    b.t.deaf = {b.f.id};
    const uint64_t from = b.l.state.index;
    b.t.add(b.l, 20);
    CHECK(b.l.g->begin() > from + 10);
}

// It never has all, since there are always new ones; but what it has is not kept for it.
TEST_CASE("group: a server that got a state and is always a little behind", "[replication]")
{
    Behind b(60);
    std::vector<Message> late;
    b.t.drops = [&](const Message& m) { if (b.f.ends && m.to == b.f.id) late.push_back(m); return b.f.ends && m.to == b.f.id; };
    while (!b.f.ends) b.t.tick();
    const uint64_t from = b.l.g->begin();
    for (int i = 0; i < 60; i++) {
        b.t.drops = [&](const Message& m) { if (m.to == b.f.id) late.push_back(m); return m.to == b.f.id; };
        b.t.add(b.l, 3);
        for (Server& s: b.t.servers) b.t.tick(s);
        REQUIRE(b.f.g->end() < b.l.g->end());
        b.t.drops = {};
        for (const auto& m: std::exchange(late, {})) b.t.hear(m);
    }
    CHECK(b.l.copies == 1);
    CHECK(b.l.g->begin() > from + 100);
}

// Pieces that say nothing.
TEST_CASE("group: a piece without what it is of", "[replication]")
{
    Behind b(60);
    const auto all = b.first();
    REQUIRE(all.size() == 8);
    for (int i = 0; i < 4; i++) {
        INFO("i " << i);
        Message m = all[0];
        auto data = std::make_shared<Entries>();
        if (i == 0) m.members.clear();
        if (i == 1) m.members.push_back(m.members[0]);
        if (i == 2) m.data = {};
        if (i == 3) m.data = data;
        b.t.hear(m);
        CHECK(b.f.begins == 0);
    }
    b.t.hear(all[0]);
    CHECK(b.f.begins == 1);
}

// What a leader that is not sure yet has in its log: its own first entry is not what is asked for.
TEST_CASE("group: the next entry of the log, confirmed or not", "[replication]")
{
    Three t(1000, 1);
    Server& l = t.lead();
    t.add(l, 3);
    CHECK_FALSE(value_or_throw(l.g->ahead()));
    Server& n = t.at(l.id % 3 + 1);
    // The others have the last one, and it is not confirmed there.
    t.drops = [&](const Message& m) { return m.to == l.id; };
    value_or_throw(l.g->propose(1, Octets(10, 7)));
    const uint64_t last = l.g->end() - 1;
    t.deliver();
    REQUIRE(n.g->end() == last + 1);
    t.deaf = {l.id};
    // It is elected, and nobody says that he has its first entry.
    t.drops = [&](const Message& m) { return m.kind == Message::Kind::ENTRIES_ANSWER; };
    Server* now = nullptr;
    for (int i = 0; i < 1000 && !now; i++) {
        t.tick();
        for (Server& s: t.servers) if (&s != &l && s.g->end() == last + 2) now = &s;
    }
    REQUIRE(now);
    CHECK_FALSE(now->g->leads());
    const auto e = value_or_throw(now->g->ahead());
    REQUIRE(e);
    CHECK(e->index == last);
    CHECK(e->bytes.size() == 10);
    // Its state has that one now.
    now->g.reset();
    now->points.push_back({{last, l.g->term(), now->points.back().state.members}, {}, false});
    t.open(*now);
    CHECK_FALSE(value_or_throw(now->g->ahead()));
}

TEST_CASE("group: a server that was opened again while a state came", "[replication]")
{
    Behind b(100);
    std::vector<Message> all = b.first();
    for (int i = 0; i < 4; i++) b.t.hear(all[size_t(i)]);
    for (const auto& m: b.of(Message::Kind::PIECE_ANSWER)) b.t.hear(m);
    REQUIRE(b.f.came.size() == 4 * PIECE);
    b.t.open(b.f);
    CHECK(b.f.came.size() == 4 * PIECE);
    // The first piece that comes says to the leader that all is gone.
    const size_t copies = b.l.copies;
    for (const auto& m: b.of(Message::Kind::PIECE)) b.t.hear(m);
    for (const auto& m: b.of(Message::Kind::PIECE_ANSWER)) { b.t.hear(m); }
    CHECK(b.l.copies == copies + 1);
    b.t.tick(5);
    CHECK(b.f.ends == 1);
    CHECK((b.f.bytes == b.l.bytes));
    CHECK(b.l.copies == copies + 1);
}

// The state is there, and the answer that says so got lost.
TEST_CASE("group: the last answer for a state is lost", "[replication]")
{
    Behind b(60);
    while (!b.f.ends) {
        for (Server& s: b.t.servers) b.t.tick(s);
        while (!b.t.net.empty() && !b.f.ends) {
            const Message m = std::move(b.t.net.front());
            b.t.net.pop_front();
            b.t.hear(m);
        }
    }
    CHECK(b.t.net.back().yes);
    b.t.net.clear();
    b.t.add(b.l, 20);
    b.t.tick(30);
    CHECK((b.f.bytes == b.l.bytes));
    CHECK(b.l.copies == 1);
    CHECK(b.f.ends == 1);
    b.t.add(b.l, 20);
    CHECK(b.l.g->begin() + 10 > b.l.g->end());
}

TEST_CASE("group: a leader that can't give its state tries again", "[replication]")
{
    for (const bool read: {true, false}) {
        INFO("read " << read);
        Behind b(60);
        (read ? b.l.bad_read : b.l.no_copy) = true;
        b.t.tick(30);
        CHECK(b.f.ends == 0);
        b.t.add(b.l, 10);
        CHECK(b.l.g->begin() + 10 > b.l.g->end());
        b.l.bad_read = b.l.no_copy = false;
        b.t.tick(30);
        CHECK(b.f.ends == 1);
        CHECK((b.f.bytes == b.l.bytes));
    }
}

TEST_CASE("group: a state that is older than the leader's log", "[replication]")
{
    Behind b(60);
    const State now = b.l.state;
    b.l.state.index = b.l.g->begin() - 2;
    b.t.tick(30);
    CHECK(b.t.pieces == 0);
    b.l.state = now;
    b.t.tick(30);
    CHECK(b.f.ends == 1);
}

TEST_CASE("group: a leader that is not sure of its state yet", "[replication]")
{
    Behind b(60);
    b.l.unsure = true;
    b.t.tick(30);
    CHECK(b.t.pieces == 0);
    b.l.unsure = false;
    b.t.tick(30);
    CHECK(b.f.ends == 1);
}

TEST_CASE("group: a server whose state is of no use", "[replication]")
{
    Three t(1000, 1);
    Server& l = t.lead();
    Server& f = t.at(l.id % 3 + 1);
    Server& other = t.at(f.id % 3 + 1);
    t.add(l, 30);
    CHECK(f.g->leader() == l.id);
    f.useless = true;
    f.bytes = {1};
    f.g->want_state(false);
    CHECK_FALSE(f.g->leads());
    CHECK(f.g->leader() == l.id);
    // Its log is as good as any: what it has counts.
    t.pieces = t.answers = 0;
    t.deaf = {other.id};
    t.add(l, 5);
    CHECK(l.state.index + 1 == l.g->end());
    CHECK(f.g->end() == l.g->end());
    t.tick(15);
    CHECK(t.answers == 0);                              // it was told not to ask
    // So does its vote. It has more than the other one, which leads when it was given that.
    t.deaf = {l.id};
    t.tick(200);
    CHECK(other.g->leads());
    CHECK_FALSE(f.g->leads());
    CHECK(f.g->leader() == other.id);
    t.deaf.clear();
    CHECK(t.lead().id != f.id);
    t.tick(20);
    t.deaf = {t.lead().id};
    const ServerID was = t.lead().id;
    for (int i = 0; i < 200 && t.lead().id == was; i++) t.tick();
    CHECK(t.lead().id == 6 - f.id - was);
    t.deaf.clear();
    Server& now = t.lead();
    t.tick(20);
    CHECK(f.g->leader() == now.id);
    CHECK(f.g->end() == now.g->end());
    // Now it asks.
    CHECK(f.begins == 0);
    f.g->want_state(true);
    t.tick(12);
    CHECK(f.ends == 1);
    CHECK_FALSE(f.useless);
    t.tick(2);
    CHECK((f.bytes == now.bytes));
    CHECK(now.copies == 1);
    // And it may lead again.
    for (int i = 0; i < 5000 && !f.g->leads(); i++) {
        t.deaf = i % 100 < 50 && t.leader() ? std::set{t.leader()->id} : std::set<ServerID>();
        t.tick();
    }
    CHECK(f.g->leads());
}

// It finds that when it is about to lead, and another one does.
TEST_CASE("group: a leader whose state is of no use", "[replication]")
{
    Three t(1000, 1);
    Server& l = t.lead();
    t.add(l, 5);
    t.make_useless(l);
    CHECK_FALSE(l.g->leads());
    CHECK(l.g->leader() == 0);
    const auto refused = l.g->propose(1, Octets(3));
    CHECK(has_error_code(refused.error(), ErrorCode::REFUSED));
    CHECK(t.lead().id != l.id);
    t.tick(30);
    CHECK(l.ends == 1);
    CHECK((l.bytes == t.lead().bytes));
}

// It alone has an entry that was confirmed. The others can't lead before they have it.
TEST_CASE("group: a server whose state is of no use has more than the others", "[replication]")
{
    Three t(1000, 1);
    Server& l = t.lead();
    Server& f = t.at(l.id % 3 + 1);
    Server& other = t.at(f.id % 3 + 1);
    t.deaf = {other.id};
    t.add(l, 5);
    const Octets had = l.bytes;
    t.make_useless(f);
    t.deaf = {l.id};
    size_t led = 0;                                     // as far as anyone can see
    for (int i = 0; i < 300 && !other.g->leads(); i++) {
        t.tick();
        led += f.g->leads() + (f.g->leader() == f.id);
    }
    CHECK(led == 0);
    REQUIRE(other.g->leads());
    CHECK((other.bytes == had));
    t.tick(20);
    CHECK(f.ends == 1);
    CHECK((f.bytes == had));
}

// With one that waits for a state and one that lost the end of its log the third one can't lead without the first.
TEST_CASE("group: a server whose state is of no use has its vote", "[replication]")
{
    Three t(1000, 1);
    Server& l = t.lead();
    Server& f = t.at(l.id % 3 + 1);
    t.add(l, 10);
    t.tick(3);
    t.make_useless(f);
    t.deaf = {l.id};
    REQUIRE(t.net.empty());
    t.tick(100);
    REQUIRE(t.leader());
    CHECK(t.leader()->id == 6 - f.id - l.id);
}

// It got the state of an older time than its log begins at. With that it could not go on.
TEST_CASE("group: a state that is too old for the server that asks", "[replication]")
{
    Three t(1000, 1);
    t.lead();
    Server& f = t.at(t.lead().id % 3 + 1);
    t.keep = 3;                                         // of this one only
    t.open(f);
    Server& l = t.lead();
    REQUIRE(l.id != f.id);
    t.add(l, 30);
    t.add(l, 1);
    const State old = l.points.front().state;
    REQUIRE(f.g->begin() > 10);
    REQUIRE(l.g->begin() == 1);
    t.make_useless(f);
    l.state.index = f.g->begin() - 2;
    t.pieces = 0;
    t.tick(12);
    CHECK(l.copies > 0);
    CHECK(t.pieces == 0);
    CHECK(f.begins == 0);
    l.state = l.g->state();
    // Also when it is not asked about that.
    Message m;
    m.kind = Message::Kind::PIECE;
    m.from = l.id;
    m.to = f.id;
    m.term = l.g->term();
    m.index = f.g->begin() - 2;
    m.index_term = old.term;
    m.members = {old.members};
    m.opening = 77;
    m.round = 1;
    auto data = std::make_shared<Entries>();
    data->owned = {1, 2};
    data->list.push_back({data->owned, 0, 0, 0});
    m.data = data;
    value_or_throw(f.g->hear(m));
    CHECK(f.begins == 0);
    m.index++;
    f.g->want_state(false);                             // it asks for none now, and takes none
    value_or_throw(f.g->hear(m));
    CHECK(f.begins == 0);
    f.g->want_state(true);
    value_or_throw(f.g->hear(m));
    CHECK(f.begins == 1);
    // One of a leader of an older term does not take the place of it.
    m.opening = 78;
    m.term--;
    value_or_throw(f.g->hear(m));
    CHECK(f.begins == 1);
    t.net.clear();
    t.tick(30);
    CHECK(f.ends == 1);
    CHECK((f.bytes == l.bytes));
}

// Whatever the network does, and whenever servers are opened again or find that their states are of no use.
TEST_CASE("group: states on a bad network", "[replication]")
{
    size_t lacking = 0, bad = 0, again = 0, compared = 0, cut_off = 0, handed = 0;
    for (const uint64_t seed: seeds(100))
    {
        INFO("seed " << seed);
        std::mt19937_64 dice(seed);
        const auto pick = [&](uint64_t n) { return dice() % n; };
        Three t(1 + pick(6), seed);
        size_t useless_now = 0;
        for (int n = 0; n < 4000; n++)
        {
            const uint64_t what = pick(1000);
            Server& s = t.servers[pick(3)];
            if (what < 600) {
                if (t.net.empty()) continue;
                const auto it = t.net.begin() + ptrdiff_t(pick(std::min<size_t>(t.net.size(), 5)));
                const Message m = *it;
                if (pick(20)) t.net.erase(it);
                if (pick(20)) t.hear(m);
            }
            else if (what < 860) t.tick(s);
            else if (what < 940) {
                if (Server* const l = t.leader()) {
                    const auto p = l->g->propose(1, Octets(1 + pick(80), uint8_t(dice())));
                    if (p) t.go_on(*l);
                }
            }
            else if (what < 962) t.point(s);
            else if (what < 972) {
                Server* const l = t.leader();
                if (l && s.id != l->id && !l->g->hands_to() && l->g->lacks(s.id, false)) {
                    value_or_throw(l->g->hand_over(s.id));
                    handed++;
                }
            }
            else if (what < 978) {
                // Its power went. What was not flushed is there or not.
                const bool half = s.coming.has_value();
                std::vector<char> kept(s.disk->pending.size());
                for (char& f: kept) f = pick(3) != 0;
                s.g.reset();
                s.disk = std::make_unique<Disk>(s.disk->after(kept));
                if (s.points.size() > 1 && pick(3) == 0) s.points.pop_back();
                useless_now = size_t(std::ranges::count_if(t.servers, [](const Server& o) { return o.useless; }));
                t.open(s);
                again += half;
            }
            else if (what < 982) {
                // Two whose states are good are needed.
                useless_now = size_t(std::ranges::count_if(t.servers, [](const Server& o) { return o.useless; }));
                if (!useless_now && !s.g->leads()) {
                    t.make_useless(s);
                    bad++;
                }
            }
            else if (what < 983 && pick(4) == 0) {
                for (int i = 0; i < 3 && t.leader() && !t.leader()->g->hands_to(); i++) t.add(*t.leader(), 1);
            }
            else if (what < 986) {
                if (t.deaf.empty()) {
                    t.deaf.insert(s.id);
                    cut_off++;
                }
                else t.deaf.clear();
            }
        }
        t.deaf.clear();
        const auto same = [&] { return std::ranges::all_of(t.servers, [&](const Server& s) { return !s.useless && s.state.index == t.servers[0].state.index; }); };
        for (int i = 0; i < 1000 && (!t.leader() || t.leader()->g->hands_to()); i++) t.tick();
        t.add(t.lead(), 1);
        for (int i = 0; i < 300 && !same(); i++) t.tick();
        CHECK(same());
        for (const Server& s: t.servers) CHECK((s.bytes == t.servers[0].bytes));
        lacking += t.lacked;
        compared += t.truth.size();
    }
    if (std::getenv("MEMORIA_TEST_SEED")) return;
    CAPTURE(lacking, bad, again, compared, cut_off, handed);
    CHECK(handed > 200);
    CHECK(lacking > 20);
    CHECK(bad > 100);
    CHECK(again > 20);
    CHECK(compared > 3000);
}

// Each piece takes long, and all of them longer than the time after which a server that says nothing is given up.
TEST_CASE("group: a state that comes slowly", "[replication]")
{
    Behind b(60);
    Server& other = b.t.at(6 - b.l.id - b.f.id);
    b.t.make_useless(b.f);
    std::vector<Message> held = b.first();
    REQUIRE(held.size() == 8);
    b.t.asks = 0;
    const auto drops = [&](const Message& m) {
        if (m.kind == Message::Kind::PIECE) held.push_back(m);
        return m.kind == Message::Kind::PIECE;
    };
    int i = 0;
    for (; i < 1000 && !b.f.ends; i++) {
        b.t.drops = drops;
        for (Server* s: {&b.l, &other, &b.f}) b.t.tick(*s);
        b.t.deliver();
        const size_t there = (b.f.came.size() + PIECE - 1) / PIECE;
        const uint64_t round = i % 9 == 8 ? there + 1 : i % 9 > 1 && there > 1 ? 2 : 0;     // the next one, or one that is there
        b.t.drops = {};
        if (round) {
            const auto it = std::ranges::find(held, round, &Message::round);
            REQUIRE(it != held.end());
            b.t.hear(Message(*it));
        }
    }
    CHECK(i > 150);
    CHECK(b.f.ends == 1);
    CHECK(b.f.begins == 1);
    CHECK(b.l.copies == 1);
    CHECK(b.t.asks == 0);                               // it does not ask while pieces come
}

// Answers that are about another copy.
TEST_CASE("group: a late answer for another state", "[replication]")
{
    for (const bool all: {true, false}) {
        INFO("all " << all);
        Behind b(60);
        const auto sent = b.first();
        REQUIRE(sent.size() == 8);
        Message m;
        m.kind = Message::Kind::PIECE_ANSWER;
        m.from = b.f.id;
        m.to = b.l.id;
        m.term = b.l.g->term();
        m.opening = sent[0].opening + 2;
        m.round = 8;
        m.yes = all;
        m.last = 5;
        b.t.hear(m);
        CHECK(b.of(Message::Kind::PIECE).empty());
        for (int i = 0; i < 10; i++) value_or_throw(b.l.g->tick());
        const auto again = b.of(Message::Kind::PIECE);
        REQUIRE(again.size() == 8);
        CHECK(again[0].round == 1);
        CHECK(again[0].opening == sent[0].opening);
        // Nor one that comes to a server that leads no more, or never did.
        Server& other = b.t.at(6 - b.l.id - b.f.id);
        m.to = other.id;
        m.opening = 0;
        m.yes = false;
        b.t.pieces = 0;
        b.t.hear(m);
        CHECK(b.t.pieces == 0);
        CHECK(other.copies == 0);
    }
}

// It had said that it has the state, and has lost all.
TEST_CASE("group: a server that lost the state that it got", "[replication]")
{
    Behind b(60);
    for (int i = 0; i < 100 && !b.f.ends; i++) {
        for (Server& s: b.t.servers) b.t.tick(s);
        while (!b.t.net.empty()) {
            const Message m = b.t.net.front();
            b.t.net.pop_front();
            // The leader hears that the state is there, and no more.
            if (!b.f.ends || (m.kind == Message::Kind::PIECE_ANSWER && m.yes)) b.t.hear(m);
        }
    }
    REQUIRE(b.f.ends == 1);
    b.f.g.reset();
    b.f.disk = std::make_unique<Disk>(Raw(4 * MB, 0));
    b.f.points = {{Group::first_state(b.t.settings(b.f)), {}, false}};
    b.t.open(b.f, true);
    b.t.tick(60);
    CHECK(b.f.ends == 2);
    CHECK((b.f.bytes == b.l.bytes));
}

// A server that led keeps nothing for the one that it gave a state to: the next leader does.
TEST_CASE("group: a leader that is deposed while it gives a state", "[replication]")
{
    Behind b(60);
    const auto sent = b.first();
    REQUIRE(sent.size() == 8);
    const uint64_t from = sent[0].index + 1;
    Server& other = b.t.at(6 - b.l.id - b.f.id);
    b.t.deaf = {b.l.id};
    for (int i = 0; i < 200 && !(other.g->leads() && other.g->term() > b.l.g->term()); i++) b.t.tick();
    REQUIRE(other.g->leads());
    b.t.deaf.clear();
    b.t.tick(20);
    CHECK((b.f.bytes == other.bytes));
    REQUIRE(b.t.leader() == &other);
    b.t.add(other, 40);
    CHECK(b.l.g->begin() > from + 20);
}

// It does not know what became of its last entries.
TEST_CASE("group: a server that leads no more gives no state", "[replication]")
{
    for (const bool leads: {true, false}) {
        INFO("leads " << leads);
        Behind b(0);
        b.t.tick(3);
        if (!leads) {
            Message m;
            m.kind = Message::Kind::VOTE_ANSWER;
            m.from = b.f.id;
            m.to = b.l.id;
            m.term = b.l.g->term() + 1;
            value_or_throw(b.l.g->hear(m));
            REQUIRE_FALSE(b.l.g->leads());
        }
        Message ask;
        ask.kind = Message::Kind::PIECE_ANSWER;
        ask.from = b.f.id;
        ask.to = b.l.id;
        ask.term = b.l.g->term();
        value_or_throw(b.l.g->hear(ask));
        CHECK(b.of(Message::Kind::PIECE).empty() == !leads);
        CHECK(b.l.copies == size_t(leads));
    }
}

// It was elected, needs the server that lacks entries to confirm its first one, and finds that its state is wrong.
TEST_CASE("group: a server that finds its state wrong while it gives it", "[replication]")
{
    Behind b(60);
    Server& other = b.t.at(6 - b.l.id - b.f.id);
    b.t.deaf = {b.l.id};
    b.t.net.clear();
    std::vector<Message> all;
    for (int i = 0; i < 100 && all.empty(); i++) {
        for (Server& s: b.t.servers) b.t.tick(s);
        while (!b.t.net.empty()) {
            const Message m = b.t.net.front();
            b.t.net.pop_front();
            if (m.kind == Message::Kind::PIECE) all.push_back(m);
            else b.t.hear(m);
        }
    }
    REQUIRE(all.size() == 8);
    REQUIRE(all[0].from == other.id);
    REQUIRE_FALSE(other.g->leads());
    b.t.make_useless(other);
    b.t.pieces = 0;
    for (const auto& m: all) b.t.hear(m);
    b.t.tick(15);
    CHECK(b.t.pieces == 0);
    CHECK(b.f.ends == 0);
    CHECK(other.g->leader() == 0);
    b.t.deaf.clear();
    b.t.tick(100);
    CHECK(b.f.ends == 1);
    CHECK(other.ends == 1);
    CHECK((b.f.bytes == b.l.bytes));
    CHECK((other.bytes == b.l.bytes));
}

// Till it is opened again.
TEST_CASE("group: nothing goes on in a group whose state was replaced", "[replication]")
{
    Behind b(60);
    std::vector<Message> late;
    for (int i = 0; i < 100 && !b.f.g->replaced(); i++) {
        for (Server& s: b.t.servers) b.t.tick(s);
        while (!b.t.net.empty() && !b.f.g->replaced()) {
            const Message m = b.t.net.front();
            b.t.net.pop_front();
            if (m.to == b.f.id) {
                value_or_throw(b.f.g->hear(m));
                late.push_back(m);
            }
            else b.t.hear(m);
        }
    }
    REQUIRE(b.f.g->replaced());
    b.t.net.clear();
    const uint64_t term = b.f.g->term();
    for (int i = 0; i < 100; i++) value_or_throw(b.f.g->tick());
    for (const auto& m: late) value_or_throw(b.f.g->hear(m));
    Message m;
    m.kind = Message::Kind::VOTE;
    m.from = b.l.id;
    m.to = b.f.id;
    m.term = term + 5;
    m.index = 1000;
    m.index_term = term;
    value_or_throw(b.f.g->hear(m));
    CHECK(b.t.net.empty());
    CHECK(b.f.g->term() == term);
    CHECK(b.f.ends == 1);
}

// The others ask to lead first, so that it does so only when it has to.
TEST_CASE("group: a server whose state is of no use lets others lead", "[replication]")
{
    for (uint64_t seed = 1; seed <= 20; seed++) {
        INFO("seed " << seed);
        Three t(1000, seed);
        Server& l = t.lead();
        Server& f = t.at(l.id % 3 + 1);
        t.add(l, 3);
        t.tick(3);
        t.make_useless(f);
        t.votes.clear();
        t.deaf = {l.id};
        for (int i = 0; i < 200 && !t.at(6 - l.id - f.id).g->leads(); i++) t.tick();
        CHECK(t.at(6 - l.id - f.id).g->leads());
        CHECK(t.votes[f.id] == 0);
    }
}

TEST_CASE("group: who could lead soon", "[replication]")
{
    Three t(1000, 1);
    Server& l = t.lead();
    Server& f = t.at(l.id % 3 + 1);
    Server& o = t.at(6 - l.id - f.id);
    t.add(l, 3);
    t.tick(3);
    for (const bool soon: {false, true}) {
        CHECK(l.g->lacks(f.id, soon) == 0);
        CHECK(l.g->lacks(o.id, soon) == 0);
        CHECK_FALSE(l.g->lacks(l.id, soon));
        CHECK_FALSE(l.g->lacks(4, soon));
        CHECK_FALSE(f.g->lacks(o.id, soon));
        CHECK_FALSE(f.g->lacks(l.id, soon));
    }
    CHECK((l.g->members().voters == std::vector<ServerID>{1, 2, 3}));

    // It answers, and gets no entries. A message has 100 bytes.
    t.drops = [&](const Message& m) { return m.to == f.id && m.kind == Message::Kind::ENTRIES && m.count; };
    for (uint64_t n = 1; n <= 5; n++) {
        t.add(l, 1);
        t.tick(2);
        CHECK(l.g->lacks(f.id, false) == n);
        CHECK(l.g->lacks(f.id, true) == (n <= 3 ? std::optional(n) : std::nullopt));
        CHECK(l.g->lacks(o.id, true) == 0);
    }
    t.drops = nullptr;
    t.tick(3);
    CHECK(l.g->lacks(f.id, true) == 0);

    // It says nothing for some ticks.
    t.deaf = {f.id};
    for (int n = 0; n < 6; n++) {
        CHECK(l.g->lacks(f.id, false).has_value() == (n <= 3));
        CHECK(l.g->lacks(f.id, true).has_value() == (n <= 3));
        CHECK(l.g->lacks(o.id, false) == 0);
        t.tick();
    }
    t.deaf.clear();
    t.tick(2);
    CHECK(l.g->lacks(f.id, true) == 0);
}

// Another leader would begin the state anew.
TEST_CASE("group: nobody leads soon while a state is given", "[replication]")
{
    Behind b(60);
    Server& o = b.t.at(6 - b.l.id - b.f.id);
    REQUIRE(b.l.g->lacks(o.id, true) == 0);
    REQUIRE(b.first().size() == 8);
    CHECK(b.l.g->lacks(o.id, false) == 0);
    CHECK_FALSE(b.l.g->lacks(o.id, true));
    CHECK_FALSE(b.l.g->lacks(b.f.id, true));
    b.t.tick(30);
    REQUIRE(b.f.ends == 1);
    CHECK(b.l.g->lacks(o.id, true) == 0);
    CHECK(b.l.g->lacks(b.f.id, true) == 0);
}

// Between two ticks: no election is waited for. The next one has all that this one had.
TEST_CASE("group: the lead goes to another server", "[replication]")
{
    Three t(1000, 1);
    Server& l = t.lead();
    Server& f = t.at(l.id % 3 + 1);
    t.add(l, 3);
    t.tick(3);
    CHECK(has_error_code(f.g->hand_over(l.id).error(), ErrorCode::REFUSED));
    CHECK(has_error_code(l.g->hand_over(l.id).error(), ErrorCode::INVALID_ARGUMENT));
    t.drops = [&](const Message& m) { return m.to == f.id && m.kind == Message::Kind::ENTRIES && m.count; };
    t.add(l, 5);
    t.drops = nullptr;
    const uint64_t term = l.g->term();
    value_or_throw(l.g->hand_over(f.id));
    CHECK(l.g->hands_to() == f.id);
    CHECK(has_error_code(l.g->propose(1, Octets(1000)).error(), ErrorCode::CONFLICT));
    t.tick(2);                                                  // it says what it lacks when it is asked
    REQUIRE(f.g->leads());
    CHECK(f.g->term() == term + 1);
    CHECK_FALSE(l.g->leads());
    CHECK(l.g->hands_to() == 0);
    CHECK((f.bytes == l.bytes));
    t.add(f, 2);

    // Now it has everything, and nothing is waited for at all.
    t.tick(3);
    value_or_throw(f.g->hand_over(l.id));
    t.deliver();
    REQUIRE(l.g->leads());
    CHECK(l.g->term() == term + 2);
    t.add(l, 2);
    t.tick(3);
    CHECK((f.bytes == l.bytes));

    // It can't: the leader goes on after ten ticks, and what it refused meanwhile left nothing.
    t.deaf = {f.id};
    value_or_throw(l.g->hand_over(f.id));
    CHECK(has_error_code(l.g->propose(1, Octets(1000)).error(), ErrorCode::CONFLICT));
    t.tick(9);
    CHECK(l.g->hands_to() == f.id);
    t.tick();
    CHECK(l.g->hands_to() == 0);
    t.deaf.clear();
    t.add(l, 3);
    t.tick(5);
    CHECK(l.g->leads());
    CHECK(l.g->term() == term + 2);
    CHECK((f.bytes == l.bytes));
}

// The log's last bytes stay, about so many, however few entries they are.
TEST_CASE("group: what the log keeps in bytes", "[replication]")
{
    for (const uint64_t mb: {0, 3, 100}) {
        INFO("MiB " << mb);
        Three t(1000, 1);
        t.keep_bytes = mb * MB;
        for (Server& s: t.servers) t.open(s);
        Server& l = t.lead();
        t.add(l, 20, 700'000);
        const uint64_t kept = l.g->end() - l.g->begin();
        if (mb == 0) CHECK(kept <= 2);                  // the last point but one is the other limit
        CAPTURE(kept);
        if (mb == 3) CHECK((kept >= 4 && kept <= 6));
        if (mb == 100) CHECK(l.g->begin() == 1);
    }
}

namespace {

// What is written to stderr meanwhile.
std::string errors(const std::function<void()>& fn)
{
    std::fflush(stderr);
    std::FILE* const file = std::tmpfile();
    const int old = ::dup(2);
    ::dup2(::fileno(file), 2);
    fn();
    std::fflush(stderr);
    ::dup2(old, 2);
    ::close(old);
    std::rewind(file);
    std::string all;
    for (int c; (c = std::fgetc(file)) != EOF;) all.push_back(char(c));
    std::fclose(file);
    return all;
}

}

TEST_CASE("group: a state that can't be given is said once, and once more after one that was", "[replication]")
{
    Behind b(60);
    const auto fails = [&] {
        b.l.no_copy = true;
        const std::string all = errors([&] { b.t.tick(30); });
        b.l.no_copy = false;
        size_t n = 0;
        for (size_t at = 0; (at = all.find("no copy now", at)) != std::string::npos; at++) n++;
        return n;
    };
    CHECK(fails() == 1);
    CHECK(fails() == 0);
    b.t.tick(30);
    REQUIRE(b.f.ends == 1);
    b.t.deaf = {b.f.id};
    b.t.add(b.l, 40);
    b.t.deaf.clear();
    CHECK(fails() == 1);
}

namespace {

Expected<void> tried(Server& l, Change what, ServerID id) { return l.g->change(what, id); }
bool conflict(const Expected<void>& st, const char* text)
{
    if (st) return false;
    INFO(st.error().message());
    CHECK(std::string(st.error().message()).find(text) != std::string::npos);
    return error_code(st.error()) == ErrorCode::CONFLICT;
}

}

// The leader is the only server left, and still sends its entries to one that has not heard that it is gone. A message has its own copy of the bytes: it may be
// on its way when whoever proposed the entry has used them for something else.
TEST_CASE("group: what a server that has gone is sent", "[replication]")
{
    Three t(1000, 1, 2);
    Server& l = t.lead();
    t.add(l, 3);
    const ServerID gone = 3 - l.id;
    value_or_throw(tried(l, Change::REMOVE, gone));
    CHECK(l.g->only_voter());
    CHECK(l.g->changed());
    Octets mine(30);
    size_t entries = 0;
    for (uint8_t n = 1; n <= 3; n++) {
        std::ranges::fill(mine, n);
        value_or_throw(l.g->propose(1, mine));
        std::ranges::fill(mine, 0xee);
        t.go_on(l);
    }
    for (const Message& m: t.net) if (m.to == gone && m.kind == Message::Kind::ENTRIES && m.count) {
        for (const auto& e: static_cast<const Entries*>(m.data.get())->list) if (e.kind == 1) {
            entries++;
            CHECK(e.bytes[0] == entries);
        }
    }
    CHECK(entries == 3);
    CHECK_FALSE(l.g->alone());
    t.deliver();
    t.tick(3);
    CHECK_FALSE(t.at(gone).g->members().has(gone));
    CHECK(l.g->alone());
}

TEST_CASE("group: servers come and go", "[replication]")
{
    Three t(1000, 1);
    Server& l = t.lead();
    t.add(l, 20);
    size_t before = 0;                                          // entries that the state has, or that nobody knows of a state for
    t.drops = [&](const Message& m) { before += m.kind == Message::Kind::ENTRIES && m.to == 4 && m.count && m.index < 20; return false; };
    Server& n = t.comes();
    CHECK(n.g->members() == Members{});
    CHECK(n.g->leader() == 0);
    // Nobody knows it: it is given nothing, and asks nobody for a vote.
    t.tick(50);
    CHECK(n.ends == 0);
    CHECK(t.votes[4] == 0);
    CHECK(t.leader() == &l);

    value_or_throw(tried(l, Change::ADD_LEARNER, 4));
    CHECK(conflict(tried(l, Change::MAKE_VOTER, 4), "server 4 does not answer"));
    CHECK(conflict(tried(l, Change::ADD_LEARNER, 5), "not confirmed yet"));
    t.deliver();
    CHECK(conflict(tried(l, Change::MAKE_VOTER, 4), "could not lead yet"));
    t.tick(20);
    CHECK(n.ends == 1);
    CHECK(before == 0);
    CHECK(n.g->loss().empty());
    CHECK((n.bytes == l.bytes));
    CHECK(l.g->members() == Members{{1, 2, 3}, {4}});
    value_or_throw(tried(l, Change::MAKE_VOTER, 4));
    CHECK_FALSE(l.g->changed());
    t.tick();
    CHECK(l.g->changed());
    for (Server& s: t.servers) CHECK(s.g->members() == Members{{1, 2, 3, 4}, {}});
    t.add(l, 3);
    t.tick();
    CHECK((n.bytes == l.bytes));

    // It leads, and the one that led goes.
    CHECK_FALSE(l.g->change(Change::REMOVE, l.id));
    value_or_throw(l.g->hand_over(4));
    t.deliver();
    t.tick(3);
    REQUIRE(t.leader() == &n);
    t.change(Change::REMOVE, l.id);
    CHECK_FALSE(l.g->members().has(l.id));
    // It gets no votes, and not a state either.
    l.useless = true;
    l.g->want_state(true);
    const size_t begins = l.begins;
    t.votes.clear();
    t.tick(100);
    for (const auto& [id, n]: t.votes) CHECK(n == 0);
    CHECK(l.begins == begins);
    CHECK(t.leader() == &n);
    t.add(n, 3);
    // Opened again it is out all the same, and so are the others in.
    l.useless = false;
    for (Server& s: t.servers) t.point(s);
    for (Server& s: t.servers) t.open(s);
    t.tick(50);
    CHECK_FALSE(l.g->leads());
    CHECK_FALSE(l.g->members().has(l.id));
    REQUIRE(t.leader());
    CHECK(t.leader() != &l);
}

// Group::Settings::begins: no entry goes to it before the state, and it promises nothing.
TEST_CASE("group: a server that begins with nothing", "[replication]")
{
    Three t(1000, 1);
    t.nothing = true;
    Server& l = t.lead();
    t.add(l, 20);
    size_t before = 0, yes = 0;
    bool there = false, held = true;
    t.drops = [&](const Message& m) {
        if (there || (t.servers.size() == 4 && t.at(4).ends)) return false;
        if (held && m.kind == Message::Kind::PIECE) return true;
        before += m.kind == Message::Kind::ENTRIES && m.to == 4 && m.count;
        yes += m.from == 4 && m.kind == Message::Kind::ENTRIES_ANSWER && (m.yes || m.whole || m.last);
        return false;
    };
    Server& n = t.comes();
    CHECK(n.g->leader() == 0);
    value_or_throw(tried(l, Change::ADD_LEARNER, 4));
    t.deliver();
    CHECK(n.g->leader() == l.id);
    t.add(l, 5);
    t.tick(5);
    CHECK(conflict(tried(l, Change::MAKE_VOTER, 4), "could not lead yet"));
    CHECK(before <= 1);                                         // that it comes
    held = false;
    SECTION("it gets the state, and then the entries") {
        for (int i = 0; i < 50 && !n.ends; i++) {
            t.add(l, 1);
            t.tick();
        }
        there = true;
        CHECK(n.ends == 1);
        CHECK(before <= 1);
        CHECK(yes == 0);
        t.tick(5);
        CHECK((n.bytes == l.bytes));
        t.change(Change::MAKE_VOTER, 4);
        value_or_throw(l.g->hand_over(4));
        t.deliver();
        t.tick(3);
        CHECK(t.leader() == &n);
    }
    SECTION("who led is gone") {
        held = true;
        t.deaf = {l.id};
        t.tick(5);
        CHECK(n.g->leader() == l.id);
        t.tick(20);
        CHECK(n.g->leader() != l.id);
        CHECK(n.g->had_vote() == 0);
        CHECK(t.votes[4] == 0);
    }
    SECTION("its disk is gone once more") {
        for (int i = 0; i < 50 && !n.ends; i++) t.tick();
        n.useless = true;
        n.points = {{State{}, {}, false}};
        *n.disk = Disk(Raw(4 * MB, 0));
        t.open(n, true);
        t.tick(30);
        there = true;
        CHECK(n.ends == 2);
        t.tick(5);
        CHECK((n.bytes == l.bytes));
    }
    SECTION("its disk is gone when it has a vote") {
        t.tick(20);
        there = true;
        t.change(Change::MAKE_VOTER, 4);
        t.add(l, 3);
        const size_t ends = n.ends;
        *n.disk = Disk(Raw(4 * MB, 0));
        n.useless = true;
        n.points = {{State{}, {}, false}};
        const bool asked = GENERATE(false, true);
        INFO((asked ? "it is asked for its vote" : "a leader says so"));
        // Before any leader has spoken to it somebody may ask for its vote.
        if (asked) t.deaf = {l.id};
        t.net.clear();
        size_t said = 0;
        t.drops = [&](const Message& m) { said += m.from == 4; return false; };
        t.open(n, true);
        t.tick(asked ? 60 : 20);
        CHECK(n.g->had_vote() != 0);
        CHECK(n.g->had_vote() != 4);
        CHECK(n.g->leader() == 0);
        CHECK(said == 0);
        CHECK(n.ends == ends);
        // For the others it does not answer, and goes.
        t.deaf.clear();
        t.change(Change::REMOVE, 4);
        CHECK(said == 0);
    }
}

TEST_CASE("group: one server becomes three, and one again", "[replication]")
{
    Three t(1000, 1, 1);
    Server& one = t.servers[0];
    REQUIRE(one.g->leads());
    CHECK(one.g->alone());
    CHECK(one.g->only_voter());
    t.add(one, 5);
    t.comes();
    t.comes();
    t.change(Change::ADD_LEARNER, 2);
    CHECK_FALSE(one.g->alone());
    CHECK(one.g->only_voter());
    t.change(Change::ADD_LEARNER, 3);
    // It leads when it is opened, whether the learners are there or not.
    t.point(one);
    t.open(one);
    CHECK(one.g->leads());
    t.change(Change::MAKE_VOTER, 2);
    CHECK_FALSE(one.g->only_voter());
    t.change(Change::MAKE_VOTER, 3);
    t.add(one, 5);
    t.tick();
    CHECK((t.at(3).bytes == one.bytes));
    value_or_throw(one.g->hand_over(3));
    t.deliver();
    t.tick(3);
    Server& three = t.at(3);
    REQUIRE(t.leader() == &three);
    t.change(Change::REMOVE, 1);
    t.change(Change::REMOVE, 2);
    CHECK(three.g->alone());
    t.deaf = {1, 2};
    t.add(three, 5);
    t.point(three);
    t.open(three);
    CHECK(three.g->leads());
}

// With the change nobody could confirm anything, also not the change.
TEST_CASE("group: no change that too few would vote for", "[replication]")
{
    // The others are gone, and it still leads for a moment.
    {
        Three t(1000, 1);
        t.comes();
        t.change(Change::ADD_LEARNER, 4);
        t.tick(5);
        Server& l = t.lead();
        t.deaf = {l.id % 3 + 1, (l.id + 1) % 3 + 1};
        t.tick(5);
        REQUIRE(l.g->leads());
        CHECK(conflict(tried(l, Change::MAKE_VOTER, 4), "of the 4 servers that would vote then, 2 answer"));
        CHECK(l.g->members() == Members{{1, 2, 3}, {4}});
        t.deaf.clear();
        t.change(Change::MAKE_VOTER, 4);
    }
    Three t(1000, 1);
    Server& l = t.lead();
    t.add(l, 5);
    t.tick();
    const ServerID other = l.id % 3 + 1, dead = other % 3 + 1;
    t.deaf = {dead};
    t.tick(5);
    REQUIRE(t.leader() == &l);
    CHECK(conflict(tried(l, Change::REMOVE, other), "of the 2 servers that would vote then, 1 answer"));
    CHECK(l.g->members() == Members{{1, 2, 3}, {}});
    // A learner has no vote, so whether others answer is nothing to it.
    t.comes();
    t.change(Change::ADD_LEARNER, 4);
    // Four with one that is dead are three.
    t.change(Change::MAKE_VOTER, 4);
    // It does not matter that the one that goes does not answer.
    t.change(Change::REMOVE, dead);
    CHECK(l.g->members().voters.size() == 3);
    t.deaf.insert(4);
    t.tick(5);
    t.comes();
    t.change(Change::ADD_LEARNER, 5);
    t.tick(10);
    // The learner itself is one of those that answer.
    t.change(Change::MAKE_VOTER, 5);
    t.deaf = {dead, 4, 5};
    t.tick(5);
    // Without it two of three answer.
    value_or_throw(tried(l, Change::REMOVE, 4));
}

TEST_CASE("group: a server goes while it gets a state", "[replication]")
{
    Three t(3, 1);
    Server& l = t.lead();
    t.add(l, 60);
    Server& n = t.comes();
    size_t given = 0;
    t.drops = [&](const Message& m) { given += m.kind == Message::Kind::PIECE; return m.kind == Message::Kind::PIECE_ANSWER && m.opening; };
    value_or_throw(tried(l, Change::ADD_LEARNER, 4));
    t.tick(15);
    REQUIRE(given > 0);
    CHECK(n.ends == 0);
    CHECK_FALSE(l.g->lacks(l.id % 3 + 1, true));                // somebody is given a state
    value_or_throw(tried(l, Change::REMOVE, 4));
    CHECK(l.g->lacks(l.id % 3 + 1, true));
    t.deliver();
    given = 0;
    t.tick(50);
    CHECK(given == 0);
    // The log does not wait for it.
    t.add(l, 30);
    CHECK(l.g->begin() + 20 > l.g->end());
}

// An empty directory with the number of a server that has a vote: what that one confirmed is forgotten, and it can't help another one to lead that lacks it.
TEST_CASE("group: a server that forgot all has no vote that counts", "[replication]")
{
    Three t(1000, 1);
    Server& l = t.lead();
    t.add(l, 5);
    t.tick();
    Server& f = t.at(l.id % 3 + 1);
    Server& late = t.at(f.id % 3 + 1);
    t.deaf = {late.id};
    t.add(l, 5);
    // The disk of the one is gone, and so is the leader.
    t.deaf = {l.id};
    *f.disk = Disk(Raw(4 * MB, 0));
    t.first = 0;                                                // it joins
    f.useless = true;
    f.points = {{Group::first_state(t.settings(f)), {}, false}};
    CHECK(f.points[0].state.members.members == Members{});
    t.open(f, true);
    t.tick(200);
    CHECK(t.leader() != &late);
    CHECK_FALSE(late.g->leads());
    // Also when it is opened once more.
    t.open(f);
    t.tick(200);
    CHECK_FALSE(late.g->leads());
    // The one that has all is back.
    t.deaf.clear();
    t.net.clear();
    t.tick(100);
    REQUIRE(t.leader());
    t.add(*t.leader(), 2);
    t.tick(3);
    CHECK((t.at(f.id).bytes == l.bytes));
    CHECK((late.bytes == l.bytes));
}
