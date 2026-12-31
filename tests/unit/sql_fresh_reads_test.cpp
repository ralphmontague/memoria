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

// The questions of servers that read what is fresh (docs/replica-reads-design.md, 7), as a model of three servers: the lead moves while an earlier leader still
// thinks that it leads, servers begin anew, notes are lost, come twice, late, and from an earlier life. RL15.

#include "../../dsl-engine/sql/lib/copies/fresh.hpp"

#include <memoria/fibers/fiber.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <memory>
#include <random>

namespace memoria::replication {
struct ProofTest {
    static void set(Proof& p, uint64_t term, uint64_t proved, uint64_t until) { p.set(term, proved, until); }
};
}

using namespace memoria;
using namespace memoria::sql;
using namespace memoria::sql::copies_impl;
using namespace std::chrono_literals;

namespace {

constexpr uint32_t A = 7;
constexpr uint64_t Lease = 30;

struct Model {
    struct Note {
        uint64_t from{}, to{};
        std::vector<uint8_t> bytes;
    };
    struct Links final: actors::Links {
        Model& model;
        const uint64_t self;
        Links(Model& m, uint64_t s): model(m), self(s) {}
        Expected<void> start(Take, Hear) override { return {}; }
        void send(uint64_t, replication::Message) override {}
        void tell(uint64_t to, uint64_t, std::vector<uint8_t> note) override
        {
            if (!model.calm && model.pick(100) < 20) return;
            model.notes.push_back({self, to, note});
        }
        void stop() noexcept override {}
    };
    struct Node {
        uint64_t id{};
        std::unique_ptr<FreshReads> reads;
        std::unique_ptr<replication::Proof> proof;
        std::unique_ptr<Links> links;
        std::unique_ptr<Bounds> bounds;
        std::map<uint32_t, Feed> databases;
        Bell bell;
        bool leads{};
        uint64_t term{}, confirmed{}, until{};
        uint64_t showing{}, shown{};        // the leader's, transactions
        Model* model{};
        Feed& feed() { return databases.at(A); }
        uint64_t place() { return feed().to->place; }
        // The leader's: its database has all that is confirmed, and shows some of it.
        void has_more()
        {
            Feed& f = feed();
            for (uint64_t i = f.cursor + 1; f.led && i <= confirmed; i++) for (uint64_t k: {2 * i - 1, 2 * i}) f.past.push_back({k, i, true, i});
            f.cursor = std::max(f.cursor, confirmed);
        }
        void shows(uint64_t number)
        {
            Feed& f = feed();
            // Some of it is on the disk.
            const uint64_t disk = std::min(f.on_disk.number, number);
            f.to->told({term, number}, {term, disk + model->pick(number - disk + 1)});
            (void)f.look();
            shown = number;
            f.to->place = std::max(f.to->place.load(), f.shown());
        }
    };

    std::mt19937_64 dice;
    bool calm{};
    uint64_t clock{1000};
    uint64_t truth{};                   // the last entry that was confirmed
    uint64_t seen{};                    // the last transaction that any session saw; an entry i has 2 i - 1 and 2 i
    uint64_t term{1}, others_until{};   // before that moment an earlier leader may confirm, and the one that leads now does not
    std::vector<std::unique_ptr<Node>> nodes;
    Node* leader{};
    std::vector<Note> notes;
    std::vector<fibers::fiber> waiters;
    size_t reached{}, ended{}, open{}, led_reads{}, behind{};
    std::vector<std::string> wrong;

    explicit Model(uint64_t seed): dice(seed)
    {
        for (uint64_t i = 1; i <= 3; i++) {
            auto n = std::make_unique<Node>();
            n->id = i;
            n->model = this;
            n->proof = std::make_unique<replication::Proof>([this] { return clock; });
            n->links = std::make_unique<Links>(*this, i);
            nodes.push_back(std::move(n));
            begins(*nodes.back(), 0);
        }
        lead(*nodes[0]);
    }
    uint64_t pick(uint64_t n) { return dice() % n; }
    Node& any() { return *nodes[pick(3)]; }

    void begins(Node& n, uint64_t place)
    {
        if (n.reads) n.reads->end();
        fibers::this_fiber::yield();
        n.reads = std::make_unique<FreshReads>();
        n.bounds = std::make_unique<Bounds>();
        n.databases.clear();
        n.databases[A].to = std::make_shared<Channel>();
        n.databases[A].to->bell = std::make_shared<Bell>();
        n.databases[A].to->place = place;
        n.leads = false;
        n.until = 0;
        replication::ProofTest::set(*n.proof, 0, 0, 0);
    }
    void lead(Node& n)
    {
        if (leader && leader != &n) others_until = std::max(others_until, leader->until);
        leader = &n;
        n.leads = true;
        n.term = ++term;
        n.confirmed = truth;
        n.feed().led = 0;
        n.feed().past.clear();
        // No proof before it could confirm something.
        replication::ProofTest::set(*n.proof, 0, 0, 0);
    }
    void step()
    {
        clock += pick(4);
        const uint64_t what = pick(100);
        if (clock > others_until) {
            Node& l = *leader;
            l.until = clock + Lease;
            replication::ProofTest::set(*l.proof, l.term, clock, l.until);
            if (what < 40 && !calm) l.confirmed = ++truth;
            if (l.feed().led != l.term && (calm || pick(100) < 30)) {       // as Storage::lead() does
                l.confirmed = truth;
                l.has_more();
                l.feed().to->about_to_show(l.term, 2 * truth);
                l.feed().led = l.term;
                l.shown = 2 * truth;
                l.showing = 0;
                l.feed().to->place = truth;
            }
        }
        if (Node& l = *leader; l.feed().led == l.term) {
            l.has_more();
            // It is about to show a point, a session sees it, and then the others may be told.
            if (l.showing) l.shows(std::exchange(l.showing, 0));
            else if (2 * l.confirmed > l.shown && (calm || pick(100) < 30)) {
                l.showing = calm ? 2 * l.confirmed : l.shown + 1 + pick(2 * l.confirmed - l.shown);
                l.feed().to->about_to_show(l.term, l.showing);
            }
            const uint64_t sees = l.showing && pick(2) ? l.showing : l.shown;
            if (l.proof->holds(l.term, clock)) {
                led_reads++;
                behind += sees < 2 * truth;
                if (sees < seen) wrong.push_back(std::format("server {} leads and shows what is up to {}, and somebody saw {}", l.id, sees, seen));
                seen = std::max(seen, sees);
            }
        }
        if (!calm) {
            if (what >= 40 && what < 44) {
                Node& n = any();
                if (&n != leader) lead(n);          // the one before does not know
            }
            else if (what >= 44 && what < 46) {
                Node& n = any();
                if (&n == leader) lead(*nodes[n.id % 3]);
                others_until = std::max(others_until, n.until);
                begins(n, pick(n.place() + 1));
            }
            else if (what >= 46 && what < 50) for (auto& n: nodes) if (n.get() != leader) n->leads = false;
        }
        if (!calm && pick(100) < 25) wait(any());
        // What came, in any order, and some of it later once more.
        for (uint64_t k = calm ? notes.size() : pick(3); k && !notes.empty(); k--) {
            const size_t i = pick(notes.size());
            const Note x = notes[i];
            if (calm || pick(100) < 70) notes.erase(notes.begin() + ptrdiff_t(i));
            if (!nodes[x.to - 1]->bounds->heard(x.bytes)) nodes[x.to - 1]->reads->heard(x.from, x.bytes);
        }
        if (notes.size() > 40) notes.erase(notes.begin());
        for (auto& n: nodes) {
            n->bounds->take();
            if (n.get() != leader && !n->leads) {           // one that does not know yet that it leads no more stays as it is
                const uint64_t most = std::min(truth, n->bounds->of(A));
                if (most > n->place() && (calm || pick(100) < 30)) n->feed().to->place += calm ? most - n->place() : 1 + pick(most - n->place());
                seen = std::max(seen, 2 * n->place());
            }
            if (!calm && pick(100) < 40) continue;
            // It may take an earlier leader for the one that leads.
            const uint64_t knows = n->leads ? n->id : calm || pick(100) < 70 ? leader->id : pick(3) + 1;
            const bool tick = calm || pick(100) < 20;
            const bool leads = n->leads && n->proof->holds(n->term, 0);
            Bounds::Shown may;
            const auto asked = n->reads->turn({.self = n->id, .leader = knows, .term = n->term, .confirmed = n->confirmed, .leads = n->leads, .proof = *n->proof,
                                  .links = n->links.get(), .databases = n->databases, .may = [&] { may.databases[A] = n->feed().may_show(n->confirmed); return may; }, .patience = 1h, .tick = tick});
            if (leads) n->bounds->tell(*n->links, n->id, {1, 2, 3}, {0, {{A, n->feed().shown()}}}, asked, may, tick);
            else n->bounds->nothing_to_tell();
            fibers::this_fiber::yield();
        }
    }
    void wait(Node& n)
    {
        open++;
        waiters.emplace_back([this, &n, begun = seen] {
            const auto r = n.reads->wait(n.bell, {A}, FreshReads::Clock::time_point::max(), {});
            open--;
            if (!r) ended++;
            else if (const uint64_t sees = n.leads && n.feed().led == n.term ? n.shown : 2 * n.place(); reached++, sees < begun) {
                wrong.push_back(std::format("server {} shows what is up to {}, and somebody had seen {} when it was asked", n.id, sees, begun));
            }
        });
        fibers::this_fiber::yield();        // it waits now
    }
};

}

TEST_CASE("copies: questions for what is fresh, a model", "[sql][copies]")
{
    size_t reached = 0, ended = 0, led_reads = 0, behind = 0;
    for (uint64_t seed = 1; seed <= 400; seed++) {
        Model m(seed);
        for (int i = 0; i < 400; i++) m.step();
        // Nobody waits for ever.
        m.calm = true;
        for (auto& n: m.nodes) n->leads = n.get() == m.leader;
        for (int i = 0; i < 200 && m.open; i++) m.step();
        INFO("seed " << seed);
        CHECK(m.open == 0);
        for (auto& n: m.nodes) n->reads->end();
        for (auto& w: m.waiters) (void)w.join();
        REQUIRE(m.wrong == std::vector<std::string>());
        reached += m.reached, ended += m.ended, led_reads += m.led_reads, behind += m.behind;
    }
    INFO(reached << " saw what is fresh, " << ended << " ended with their server");
    CHECK(reached > 10000);
    CHECK(ended > 100);
    INFO(led_reads << " reads where it is led, " << behind << " of them of less than what is confirmed");
    CHECK(behind > 1000);
}
