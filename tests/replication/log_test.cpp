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

// A group's log on the disk (memoria/replication/log.hpp): power cuts, damage,
// and three servers over such logs.

#include <memoria/replication/log.hpp>

#include <memoria/core/error_adapters.hpp>
#include <memoria/introspect/store/registry.hpp>

#include "power_cut_disk.hpp"
#include "message_limit.hpp"
#include "seeds.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <deque>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::replication;
using test::Disk;
using test::DiskDevice;
using test::Raw;

namespace {

constexpr uint64_t MB = 1ull << 20;

using LogP = std::unique_ptr<Log>;

std::vector<uint8_t> body(uint64_t n, size_t size)
{
    std::vector<uint8_t> out(size);
    for (size_t i = 0; i < size; i++) out[i] = uint8_t(n * 31 + i * 7 + i / 251);
    return out;
}

struct Item {
    uint64_t term{};
    uint8_t kind{};
    std::vector<uint8_t> bytes;
    bool operator==(const Item&) const = default;
};

// The log as it should be.
struct Model {
    Kept kept;
    uint64_t begin{1}, begin_term{};
    std::vector<Item> items;
    bool operator==(const Model&) const = default;

    uint64_t end() const { return begin + items.size(); }
    uint64_t term(uint64_t i) const { return i < begin ? begin_term : items[i - begin].term; }

    void perform(const Write& w)
    {
        if (w.restart) {
            items.clear();
            begin = w.state_index + 1;
            begin_term = w.state_term;
        }
        else if (w.cut_from) items.resize(w.cut_from - begin);
        for (uint64_t i = 0; i < w.count; i++) {
            Item e;
            for (const TermStart& t: w.terms) {
                if (t.index <= w.first + i) e.term = t.term;
            }
            if (w.own == Write::Own::NONE) {
                const auto& one = static_cast<const Entries*>(w.data.get())->list[w.skip + i];
                e.kind = one.kind;
                e.bytes.assign(one.bytes.begin(), one.bytes.end());
            }
            else e.kind = w.own == Write::Own::BEGIN ? KIND_BEGIN : KIND_MEMBERS;
            items.push_back(std::move(e));
        }
        if (w.kept) kept = *w.kept;
    }
};

Model read(const Log& log, uint64_t from = 0)
{
    Model m;
    m.kept = log.opening().kept;
    m.begin = log.begin();
    m.begin_term = log.opening().begin_term;
    auto entries = value_or_throw(log.read(std::max(from, log.begin()), log.end()));
    for (const auto& e: entries->list) m.items.push_back({0, e.kind, {e.bytes.begin(), e.bytes.end()}});
    return m;
}

// Terms are not read back with the entries: Kept has them.
Model without_terms(Model m)
{
    for (Item& i: m.items) i.term = 0;
    return m;
}

std::shared_ptr<const Entries> entries(std::mt19937_64& rnd, uint64_t count, size_t size)
{
    auto out = std::make_shared<Entries>();
    std::vector<size_t> sizes;
    for (uint64_t i = 0; i < count; i++) {
        const auto b = body(rnd(), rnd() % (size + 1));
        sizes.push_back(b.size());
        out->owned.insert(out->owned.end(), b.begin(), b.end());
    }
    size_t at = 0;
    for (size_t s: sizes) {
        out->list.push_back({std::span(out->owned).subspan(at, s), 0, uint8_t(rnd() % 5), 0});
        at += s;
    }
    return out;
}

// One write such as a core asks for; `floor`: what is confirmed. `state`: it may
// take one from a leader, of entries that the log lacks or has of another term.
Write random_write(std::mt19937_64& rnd, const Model& m, uint64_t floor, State* state = nullptr)
{
    Write w;
    Kept kept = m.kept;
    uint64_t last = m.end() - 1;
    floor = std::max(floor, m.begin - 1);
    if (state && rnd() % 6 == 0) {
        kept.term++;
        kept.vote = 0;
        w.promise = true;
        last = m.begin + rnd() % (m.items.size() + 4);
        *state = {last, kept.term, {last - rnd() % 2, {{1, 2, 3}, {4 + rnd() % 5}}}};
        w.restart = true;
        w.state_index = state->index;
        w.state_term = state->term;
        kept.terms.clear();
        kept.members = {state->members};
    }
    else if (rnd() % 5 == 0 && last > floor) {
        w.cut_from = last - rnd() % (last - floor);
        last = w.cut_from - 1;
        while (!kept.terms.empty() && kept.terms.back().index > last) kept.terms.pop_back();
    }
    if (rnd() % 6 == 0) {
        kept.term++;
        kept.vote = rnd() % 3;
        w.promise = true;
    }
    if (rnd() % 4) {
        w.first = last + 1;
        if (kept.terms.empty() || kept.terms.back().term != kept.term) kept.terms.push_back({w.first, kept.term});
        w.terms = {{w.first, kept.term}};
        if (rnd() % 8 == 0) {
            w.count = 1;
            w.own = Write::Own::MEMBERS;
            kept.members.push_back({w.first, Members{{1, 2, 3}, {4 + rnd() % 5}}});
            w.promise = true;
        }
        else {
            w.skip = rnd() % 3;
            w.count = 1 + rnd() % 4;
            w.data = entries(rnd, w.skip + w.count, rnd() % 6 ? 300 : 9000);
        }
    }
    if (kept != m.kept) w.kept = kept;
    return w;
}

const State NEW{0, 0, {0, {{1, 2, 3}, {}}}};

LogP open(Disk& disk, bool fresh, const State& state = NEW)
{
    introspect::store::init_memoria();
    return value_or_throw(Log::open(std::make_unique<DiskDevice>(disk), fresh,
        Log::Start{1, state, 8}));
}

struct Flushes {
    explicit Flushes(bool one) { ::setenv("MEMORIA_SWMR_SINGLE_FLUSH", one ? "1" : "0", 1); }
    ~Flushes() { ::unsetenv("MEMORIA_SWMR_SINGLE_FLUSH"); }
};

// What an open makes of the log for a state that is on the disk already, when
// the log does not begin after it yet.
Model with_state(Model m, const State& state, bool lost)
{
    if (m.end() <= state.index || m.term(state.index) != state.term) {
        m.items.clear();
        m.begin = state.index + 1;
        m.begin_term = state.term;
        m.kept.terms.clear();
        std::erase_if(m.kept.members, [&](const MembersAt& c) { return !lost || c.index <= state.index; });
        m.kept.members.insert(m.kept.members.begin(), state.members);
    }
    return m;
}

bool same_promises(const Kept& a, const Kept& b) {
    return a.term == b.term && a.vote == b.vote && a.members.back() == b.members.back();
}

}

TEST_CASE("log: what is kept, as bytes", "[replication]")
{
    Kept k{7, 3, false, {{1, 2}, {9, 7}}, {{0, {{1, 2, 3}, {}}}, {5, {{1, 2}, {4, 5}}}}};
    const auto bytes = to_bytes(k);
    CHECK(value_or_throw(kept_of(bytes)) == k);
    CHECK(value_or_throw(kept_of(to_bytes(Kept{0, 0, true, {}, {{}}}))) == Kept{0, 0, true, {}, {{}}});
    for (size_t n = 0; n < bytes.size(); n++) {
        CHECK_FALSE(kept_of(std::span(bytes).first(n)));
    }
    for (size_t n = 0; n < bytes.size(); n++) {
        auto other = bytes;
        other[n] ^= 0xFF;
        if (auto r = kept_of(other)) CHECK(*r != k);        // and no huge vector
    }
}

// Whatever a power cut leaves: the log as after the last write that was
// confirmed, or as after the one under way.
TEST_CASE("log: a cut at every operation", "[replication]")
{
    size_t opened = 0, lost = 0, kept_new = 0, behind = 0, restarted = 0;
    for (uint32_t run = 0; run < 8; run++)
    {
        const bool one_flush = run % 4 != 3;
        const Flushes flushes(one_flush);
        Disk base(Raw(4 * MB, 0));
        { open(base, true); }
        const Raw image = base.durable;

        Model before, now;
        State state;                        // on the disk before the log is told
        bool promise = false;
        uint64_t barriers = 0;
        const auto work = [&](Disk& disk) {
            std::mt19937_64 rnd(100 + run);
            before = now = Model{};
            now.kept.members = before.kept.members = {{0, Members{{1, 2, 3}, {}}}};
            promise = false;
            state = NEW;
            auto log = open(disk, false);
            for (int n = 0; n < 25; n++)
            {
                before = now;
                std::vector<Write> writes;
                promise = false;
                for (uint64_t c = 0; c <= rnd() % 2; c++) {
                    writes.push_back(random_write(rnd, now, 0, run % 2 ? &state : nullptr));
                    promise = promise || writes.back().promise;
                    now.perform(writes.back());
                }
                barriers = disk.barriers;
                value_or_throw(log->perform(writes));
                CHECK(log->end() == now.end());
                before = now;
            }
        };
        Disk whole(image);
        work(whole);
        const uint64_t total = whole.operations;
        {
            auto log = open(whole, false, state);
            CHECK(log->loss() == "");
            CHECK(read(*log) == without_terms(now));
            restarted += now.begin > 1 && !now.items.empty();
        }
        std::mt19937 rnd(run);
        for (uint64_t k = 1; k <= total; k++)
        {
            Disk disk(image);
            disk.cut_at = k;
            // At its closing the store says nothing.
            try { work(disk); }
            catch (const std::exception&) {}
            REQUIRE(disk.cut);
            const bool first_point = one_flush && promise && disk.barriers > barriers && before != now;
            for (int c = 0; c < 4; c++)
            {
                INFO("run " << run << ", cut at " << k << " of " << total << ", case " << c);
                std::vector<char> kept(disk.pending.size(), c != 0);
                if (c > 1) for (char& f: kept) f = rnd() % 3 != 0;
                Disk again(disk.after(kept));
                std::string loss;
                {
                    auto log = open(again, false, state);
                    loss = log->loss();
                    Model found = read(*log);
                    const Model old = without_terms(with_state(before, state, !loss.empty()));
                    CHECK(found.kept.whole == loss.empty());
                    CHECK(log->opening().lost == !loss.empty());
                    found.kept.whole = true;
                    REQUIRE((found == old || found == without_terms(now)));
                    if (found != without_terms(now) && before.end() <= state.index) {
                        CHECK(loss != "");
                        behind++;
                    }
                    else lost += !loss.empty();
                    // The second point of a promise is under way: it is safe.
                    if (first_point) CHECK(same_promises(found.kept, now.kept));
                    kept_new += found == without_terms(now) && before != now;
                }
                opened++;
                // Once found, a loss stays known.
                again.go_on();
                auto log = open(again, false, state);
                CHECK(log->loss() == "");
                CHECK(log->opening().kept.whole == loss.empty());
            }
        }
    }
    CAPTURE(opened, lost, kept_new, behind, restarted);
    CHECK(behind > 50);
    CHECK(restarted > 2);
    CHECK(opened > 1000);
    CHECK(lost > 100);
    CHECK(kept_new > 100);
}

// A loss that was found, and the power goes before that is written.
TEST_CASE("log: a loss is found again", "[replication]")
{
    const Flushes flushes(true);
    Disk disk(Raw(4 * MB, 0));
    std::mt19937_64 rnd(1);
    Model m;
    {
        auto log = open(disk, true);
        m.kept = log->opening().kept;
        for (int n = 0; n < 10; n++) {
            Write w = random_write(rnd, m, 0);
            w.promise = false;
            m.perform(w);
            value_or_throw(log->perform({&w, 1}));
        }
    }
    // The last point's first write is torn away: a commit of which the header is there.
    std::optional<Raw> torn;
    for (uint64_t k = 1; !torn; k++) {
        Disk one(disk.durable);
        one.cut_at = k;
        try {
            auto log = open(one, false);
            Write w;
            w.first = log->end();
            w.count = 3;
            w.terms = {{w.first, m.kept.term}};
            w.data = entries(rnd, 3, 3000);
            value_or_throw(log->perform({&w, 1}));
        }
        catch (const std::exception&) {}
        REQUIRE(one.cut);
        for (size_t left = 0; left < one.pending.size() && !torn; left++) {
            std::vector<char> kept(one.pending.size(), 1);
            kept[left] = 0;
            Disk again(one.after(kept));
            const Raw raw = again.durable;
            if (!open(again, false)->loss().empty()) torn = raw;
        }
    }
    size_t found = 0;
    for (uint64_t k = 1; ; k++) {
        Disk one(*torn);
        one.cut_at = k;
        std::string error;
        try { open(one, false); }
        catch (const std::exception& e) { error = e.what(); }
        if (!one.cut) break;
        for (int c = 0; c < 8; c++) {
            INFO("cut at " << k << ", case " << c << ", torn " << one.torn << ", " << one.barriers << " flushes, error " << error);
            std::vector<char> kept(one.pending.size());
            for (char& f: kept) f = c == 0 || rnd() % 2;
            std::string what;
            for (size_t i = 0; i < kept.size(); i++) {
                what += fmt::format(" {}+{}{}", one.pending[i].pos, one.pending[i].bytes.size(), kept[i] ? "" : " lost");
            }
            INFO(what);
            Disk again(one.after(kept));
            auto log = open(again, false);
            CHECK_FALSE(log->opening().kept.whole);
            found++;
        }
    }
    CHECK(found > 10);
}

// One damaged block: what is before it stays, or the state's entries only, and
// it is said. A promise is never forgotten without a word.
TEST_CASE("log: a damaged block", "[replication]")
{
    for (int way = 0; way < 4; way++)
    {
        const bool promise_last = way & 1, closed = way & 2;
        INFO((promise_last ? "a promise last" : "entries last") << (closed ? ", closed" : ""));
        Raw open_image;
        const Flushes flushes(true);
        Disk disk(Raw(4 * MB, 0));
        std::mt19937_64 rnd(5);
        Model m;
        {
            auto log = open(disk, true);
            m.kept = log->opening().kept;
            for (int n = 0; n < 60; n++) {
                Write w;
                w.first = m.end();
                w.count = 1 + rnd() % 3;
                Kept kept = m.kept;
                if (n == 50) {
                    w.count = 1;
                    w.own = Write::Own::MEMBERS;
                    kept.members.push_back({w.first, {{1, 2, 3}, {4}}});
                    w.promise = true;
                }
                if (n == 20 || (n == 59 && promise_last)) {
                    kept.term++;
                    kept.vote = 2;
                    w.promise = true;
                }
                if (kept.terms.empty() || kept.terms.back().term != kept.term) kept.terms.push_back({w.first, kept.term});
                w.terms = {{w.first, kept.term}};
                w.data = entries(rnd, w.count, 5000);
                if (kept != m.kept) w.kept = kept;
                m.perform(w);
                value_or_throw(log->perform({&w, 1}));
            }
            // Not closed: the last point has one flush, and an open can leave it.
            if (!closed) open_image = disk.durable;
        }
        if (!closed) disk = Disk(open_image);
        const uint64_t applied = 30;
        const Model all = without_terms(m);
        size_t prefixes = 0, shortest = 0, refused = 0, untouched = 0, before = 0;
        for (uint64_t at = 0; at < disk.durable.size(); at += 4096)
        {
            if (std::ranges::all_of(std::span(disk.durable).subspan(at, 4096), [](uint8_t b) { return b == 0; })) continue;
            INFO("block at " << at);
            Disk damaged(disk.durable);
            for (int i = 0; i < 8; i++) damaged.now[at + 200 + i] ^= 0xA5;
            damaged.durable = damaged.now;
            LogP log;
            std::string error;
            try {
                log = open(damaged, false, State{applied, m.term(applied), NEW.members});
            }
            catch (const std::exception& e) {
                error = e.what();
            }
            if (!log) {
                INFO(error);
                CHECK(error != "");
                refused++;
                continue;
            }
            // Those that the state has are read when another server wants them.
            Model found = read(*log, applied + 1);
            before += !log->read(log->begin(), applied + 1);
            CHECK(found.kept.whole == log->loss().empty());
            CHECK(same_promises(found.kept, m.kept));
            if (log->loss().empty()) {
                CHECK(std::ranges::equal(found.items, std::span(all.items).subspan(applied)));
                untouched++;
                continue;
            }
            REQUIRE(log->begin() <= applied + 1);
            REQUIRE(log->end() > applied);
            REQUIRE(found.items.size() == log->end() - applied - 1);
            for (size_t i = 0; i < found.items.size(); i++) {
                REQUIRE(found.items[i] == all.items[applied + i]);
            }
            (found.items.empty() ? shortest : prefixes)++;
            // It goes on.
            Write w;
            w.first = log->end();
            w.count = 2;
            w.terms = {{w.first, 9}};
            w.data = entries(rnd, 2, 3000);
            value_or_throw(log->perform({&w, 1}));
            CHECK(value_or_throw(log->read(w.first, w.first + 2))->list.size() == 2);
        }
        CAPTURE(prefixes, shortest, refused, untouched, before);
        CHECK(before > 0);
        CHECK(prefixes > 5);
        CHECK(shortest > 0);
        CHECK(refused < 6);
        CHECK(untouched > 5);
    }
}

// The state came from the leader, and the power went before the log began
// after it: what the log has at that entry was never confirmed.
TEST_CASE("log: a state of another term than the log", "[replication]")
{
    Disk disk(Raw(4 * MB, 0));
    std::mt19937_64 rnd(3);
    Model m;
    {
        auto log = open(disk, true);
        m.kept = log->opening().kept;
        for (int n = 0; n < 30; n++) {
            const Write w = random_write(rnd, m, 0);
            m.perform(w);
            value_or_throw(log->perform({&w, 1}));
        }
    }
    const uint64_t at = m.end() / 2;
    const Members others{{1, 2, 3, 4}, {}};
    for (int again = 0; again < 2; again++) {
        auto log = open(disk, false, State{at, 1000, {at - 1, others}});
        CHECK(log->loss() == "");
        const Opening& o = log->opening();
        CHECK(o.kept.whole);
        CHECK(o.begin == at + 1);
        CHECK(o.end == at + 1);
        CHECK(o.begin_term == 1000);
        CHECK(o.kept.members == std::vector{MembersAt{at - 1, others}});
        CHECK(o.kept.terms.empty());
        CHECK(o.kept.term == m.kept.term);
        CHECK(o.kept.vote == m.kept.vote);
    }
}

namespace {

// Servers of a core and a log each, and disks that lose their power.
struct Group {
    struct Server {
        ServerID id{};
        std::unique_ptr<Disk> disk;
        LogP log;
        std::optional<Core> core;
        State state;                        // the one on the disk; `applied` is in memory
        uint64_t applied{};
    };

    std::mt19937_64 rnd;
    std::vector<Server> servers;
    std::vector<Message> network;
    test::MessageLimit limit{100'000};
    std::vector<Item> truth{{}};
    std::map<uint64_t, ServerID> leaders;
    size_t cuts{}, losses{}, sent_states{};

    Group(uint64_t seed, size_t n): rnd(seed), servers(n)
    {
        for (size_t i = 0; i < n; i++) {
            servers[i].id = i + 1;
            for (size_t v = 1; v <= n; v++) servers[i].state.members.members.voters.push_back(v);
            servers[i].disk = std::make_unique<Disk>(Raw(4 * MB, 0));
            open(servers[i], true);
        }
    }

    void open(Server& s, bool fresh)
    {
        s.log = value_or_throw(Log::open(std::make_unique<DiskDevice>(*s.disk), fresh, {s.id, s.state, 8}));
        losses += !s.log->loss().empty();
        Opening o = s.log->opening();
        o.number = rnd() | 1;
        o.seed = rnd();
        s.applied = s.state.index;
        s.core.emplace(std::move(o), Params{});
        after(s);
    }

    void crash(Server& s, bool open_again = true)
    {
        s.core.reset();
        s.log.reset();
        std::vector<char> kept(s.disk->pending.size());
        for (char& f: kept) f = rnd() % 3 != 0;
        s.disk = std::make_unique<Disk>(s.disk->after(kept));
        cuts++;
        if (open_again) open(s, false);
    }

    // Writes at once; the power may go meanwhile.
    void after(Server& s)
    {
        while (true)
        {
            Output out = s.core->take();
            for (Message& m: out.messages) {
                if (m.kind == Message::Kind::ENTRIES && m.count) {
                    m.data = value_or_throw(s.log->read(m.index + 1, m.index + m.count + 1, out.writes));
                }
                limit.sent();
                network.push_back(std::move(m));
            }
            for (ServerID to: out.states) {
                Message m = value_or_throw(s.core->state_message(to, s.applied));
                network.push_back(m);
                s.core->state_sent(to, s.applied);
                sent_states++;
            }
            // A state that came is the store's before the log begins anew after it.
            for (const Write& w: out.writes) {
                if (w.restart) {
                    s.applied = w.state_index;
                    s.state = {w.state_index, w.state_term, w.kept->members.back()};
                }
            }
            check(s, out);
            if (out.writes.empty()) return;
            if (!s.log->perform(out.writes)) {
                crash(s);
                return;
            }
            s.core->written(out.writes.back().number);
        }
    }

    void check(Server& s, const Output& out)
    {
        const uint64_t apply = out.apply;
        if (s.core->role() == Role::LEADER) {
            REQUIRE(leaders.try_emplace(s.core->term(), s.id).first->second == s.id);
        }
        if (apply <= s.applied) return;
        auto got = value_or_throw(s.log->read(s.applied + 1, apply + 1));
        for (const auto& e: got->list) {
            const uint64_t i = ++s.applied;
            Item item{s.core->term_of(i), e.kind, {e.bytes.begin(), e.bytes.end()}};
            if (i == truth.size()) truth.push_back(item);
            REQUIRE(i < truth.size());
            REQUIRE(truth[i] == item);
        }
    }

    void step()
    {
        const uint64_t what = rnd() % 100;
        Server& s = servers[rnd() % servers.size()];
        if (what < 60) {
            if (network.empty()) return;
            const size_t n = rnd() % std::min<size_t>(network.size(), 5);
            Message m = std::move(network[n]);
            network.erase(network.begin() + std::ptrdiff_t(n));
            Server& to = servers[m.to - 1];
            value_or_throw(to.core->step(m));
            after(to);
        }
        else if (what < 85) {
            s.core->tick();
            after(s);
        }
        else if (what < 94) {
            for (Server& one: servers) {
                if (one.core->role() == Role::LEADER) {
                    const uint64_t count = 1 + rnd() % 4;
                    value_or_throw(one.core->propose(count, entries(rnd, count, 2000)));
                    after(one);
                }
            }
        }
        else if (what < 96) {
            // The state's point, and the log is shorter by what it has.
            if (s.applied > s.state.index) {
                s.state = value_or_throw(s.core->state_at(s.applied));
                if (rnd() % 2) {
                    s.core->dropped(s.state.index + 1);
                    if (!s.log->drop_before(s.state.index + 1)) crash(s);
                }
            }
        }
        else if (what < 98) {
            if (rnd() % 3 == 0) s.disk->cut_at = s.disk->operations + 1 + rnd() % 12;
        }
        else if (rnd() % 4 == 0) {
            // All at once.
            network.clear();
            for (Server& one: servers) crash(one, false);
            for (Server& one: servers) open(one, false);
        }
    }

    void heal()
    {
        for (Server& s: servers) s.disk->cut_at = 0;
        size_t target = 0;
        for (int n = 0; n < 3000; n++)
        {
            for (Server& s: servers) {
                s.core->tick();
                after(s);
            }
            for (int c = 0; c < 200 && !network.empty(); c++) {
                Message m = std::move(network.front());
                network.erase(network.begin());
                value_or_throw(servers[m.to - 1].core->step(m));
                after(servers[m.to - 1]);
            }
            const auto leader = std::ranges::find_if(servers, [](Server& s) { return s.core->role() == Role::LEADER; });
            if (leader == servers.end()) continue;
            if (!target) {
                target = value_or_throw(leader->core->propose(1, entries(rnd, 1, 100)));
                after(*leader);
            }
            if (std::ranges::all_of(servers, [&](Server& s) { return s.applied >= target && s.core->whole(); })) return;
        }
        FAIL("no progress");
    }
};

}

// The answer of a log that saw all its changes is that of one opened just now.
TEST_CASE("log: the last bytes of it", "[replication]")
{
    for (uint64_t seed = 1; seed <= 6; seed++) {
        std::mt19937_64 rnd(seed);
        const size_t size = seed <= 3 ? 3'000 : 600'000;
        const uint64_t bytes = std::array<uint64_t, 3>{0, 20, 4}[seed % 3] * size;
        Disk disk(Raw((seed <= 3 ? 8 : 64) * MB, 0));
        const LogP log = open(disk, true);
        CHECK(log->last(bytes) == 1);
        std::map<uint64_t, size_t> sizes;
        std::set<uint64_t> answers;
        for (int step = 0; step < 100; step++) {
            INFO("seed " << seed << ", step " << step);
            Write w;
            w.first = log->end();
            if (rnd() % 6 == 0 && log->end() > log->begin() + 8) {
                w.first = w.cut_from = log->end() - rnd() % 8;
                sizes.erase(sizes.lower_bound(w.cut_from), sizes.end());
            }
            w.count = 1 + rnd() % 3;
            w.terms = {{w.first, 1}};
            const auto data = entries(rnd, w.count, size);
            w.data = data;
            for (uint64_t i = 0; i < w.count; i++) sizes[w.first + i] = data->list[i].bytes.size();
            uint64_t before = rnd() % 4 == 0 ? log->last(bytes) : 0;
            if (before > log->begin()) before -= rnd() % (before - log->begin());       // also in the middle of a block
            if (rnd() % 10 == 0) before = log->begin() + rnd() % (std::min<uint64_t>(log->end() - log->begin(), 4) + 1);    // for another reason
            value_or_throw(log->perform(std::span(&w, 1), before > log->begin() && !w.cut_from ? before : 0));
            if (rnd() % 3) continue;                    // it looks at several blocks at once then
            const uint64_t last = log->last(bytes);
            answers.insert(last);
            REQUIRE(last >= log->begin());
            REQUIRE(last <= log->end());
            size_t all = 0;
            for (auto it = sizes.lower_bound(last); it != sizes.end(); ++it) all += it->second;
            REQUIRE(all <= bytes + MB);                 // no block is larger
            Disk same(disk.durable);
            REQUIRE(open(same, false, {log->begin() - 1, log->begin() > 1, NEW.members})->last(bytes) == last);
            if (last > log->begin()) {
                // The entry before belongs to a block that was not needed.
                size_t with = 0;
                for (auto it = sizes.lower_bound(last); it != sizes.end(); ++it) with += it->second + 64;
                CHECK(with + 2 * size + MB / 4 >= bytes / 2);
            }
        }
        CAPTURE(seed);
        CHECK(answers.size() > 15);
    }
}

TEST_CASE("log: three servers and power cuts", "[replication]")
{
    introspect::store::init_memoria();
    const Flushes flushes(true);
    size_t cuts = 0, losses = 0, states = 0, confirmed = 0, elections = 0;
    for (uint64_t seed: seeds(40))
    {
        INFO("seed " << seed);
        Group g(seed, 3);
        for (int n = 0; n < 4000; n++) g.step();
        g.heal();
        cuts += g.cuts;
        losses += g.losses;
        states += g.sent_states;
        confirmed += g.truth.size();
        elections += g.leaders.size();
    }
    if (std::getenv("MEMORIA_TEST_SEED")) return;
    CAPTURE(cuts, losses, states, confirmed, elections);

    CHECK(cuts > 200);
    CHECK(losses > 20);
    CHECK(states > 40);
    CHECK(confirmed > 5000);
    CHECK(elections > 80);
}
