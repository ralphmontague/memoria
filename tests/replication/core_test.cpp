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

// The laws RC1 to RC8 of a group's core (docs/raft-core-design.md): random
// schedules over a network and disks that are made here.

#include <memoria/core/error_adapters.hpp>
#include <memoria/replication/core.hpp>

#include "message_limit.hpp"
#include "seeds.hpp"

#include <catch2/generators/catch_generators.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::replication;
using Kind = Message::Kind;

namespace {

struct Entry {
    uint64_t term{};
    uint64_t id{};          // 0: a leader's first, 1: of the members
    bool operator==(const Entry&) const = default;
};
using Batch = std::vector<Entry>;

struct Broken: std::runtime_error {
    using std::runtime_error::runtime_error;
};

template <typename... A>
void need(bool good, const A&... what)
{
    if (!good) {
        std::ostringstream out;
        (out << ... << what);
        throw Broken(out.str());
    }
}

// What happens, to look into a seed: REPLICATION_TRACE=1.
template <typename... A>
void trace(const A&... what)
{
    static const bool on = std::getenv("REPLICATION_TRACE");
    if (on) {
        (std::cerr << ... << what) << "\n";
    }
}

std::string text(const Kept& k)
{
    std::ostringstream out;
    out << "term " << k.term << " vote " << k.vote << (k.whole ? "" : " not whole");
    for (const MembersAt& c: k.members) {
        out << " [" << c.index << ":";
        for (ServerID id: c.members.voters) out << " " << id;
        for (ServerID id: c.members.learners) out << " (" << id << ")";
        out << "]";
    }
    return out.str();
}

// What a server has: its log's store and its state's last point.
struct Disk {
    Kept kept;
    uint64_t begin{1}, begin_term{};
    std::deque<Entry> log;
    uint64_t state{}, state_term{};

    uint64_t end() const { return begin + log.size(); }
    const Entry& at(uint64_t index) const { return log.at(index - begin); }

    void perform(const Write& w)
    {
        if (w.cut_from) {
            log.resize(std::min<uint64_t>(log.size(), w.cut_from - std::min(begin, w.cut_from)));
        }
        if (w.restart) {
            log.clear();
            begin = w.state_index + 1;
            state = w.state_index;
            begin_term = state_term = w.state_term;
        }
        if (w.count)
        {
            need(w.first == end(), "a write at ", w.first, ", the log ends at ", end());
            const Batch* data = static_cast<const Batch*>(w.data.get());
            for (uint64_t i = 0; i < w.count; i++) {
                uint64_t term = 0;
                for (const TermStart& t: w.terms) {
                    if (t.index <= w.first + i) term = t.term;
                }
                Entry e{term, w.own == Write::Own::MEMBERS ? 1u : 0u};
                if (w.own == Write::Own::NONE) {
                    e.id = data->at(w.skip + i).id;
                    need(!data->at(w.skip + i).term || data->at(w.skip + i).term == term, "a term is wrong");
                }
                log.push_back(e);
            }
        }
        if (w.kept) kept = *w.kept;
    }

    void drop_before(uint64_t index)
    {
        if (index <= begin) return;
        begin_term = at(index - 1).term;
        log.erase(log.begin(), log.begin() + std::ptrdiff_t(index - begin));
        begin = index;
    }
};

struct Server {
    ServerID id{};
    Disk disk, memory;
    std::optional<Disk> before;         // without the last write, if that may be lost
    bool before_told{};                 // the core knows of that write
    std::deque<Write> writing;
    std::optional<Core> core;
    uint64_t applied{};
    bool lost{};                        // entries were lost, and nothing was written since: an open finds it again
    bool yields{};
    bool hurt{};                        // it lost what it had confirmed
    std::map<uint64_t, uint64_t> reads; // by ticket: what was confirmed when it was asked for
    uint64_t reads_term{};

    bool up() const { return core.has_value(); }
};

struct Packet {
    Message message;
};

struct Settings {
    size_t servers{3};
    Params params;
    int lose{5}, twice{5};              // of 100 messages
    int wild{};                 // of 100 steps: more crashes, cuts and changes
    int steps{4000};
    bool crashes{true}, torn{true}, damage{true}, cuts{true}, changes{true}, drops{true};
    int hands{};                // of 100 times that something is proposed: the lead goes to another one instead
    bool yields{};              // some servers would rather not lead, till they are opened again
};

class World {
public:
    std::mt19937_64 rnd;
    Settings set;
    std::map<ServerID, Server> servers;
    std::vector<Packet> network;
    test::MessageLimit limit{100'000};
    std::set<std::pair<ServerID, ServerID>> cut;        // from, to

    std::vector<Entry> truth{{}};                       // what is confirmed, by index
    std::map<uint64_t, ServerID> leaders;
    uint64_t next_id{2}, openings{};
    uint64_t elections{}, damaged{}, torn{}, states{}, members_changed{}, reads_answered{}, cuts_back{}, yields{}, handed{}, led_after{};
    std::map<uint64_t, ServerID> hands;                 // who was asked to lead after a term

    World(uint64_t seed, Settings s): rnd(seed), set(std::move(s))
    {
        Members first;
        for (ServerID id = 1; id <= set.servers; id++) first.voters.push_back(id);
        for (ServerID id = 1; id <= set.servers; id++) add_server(id, first);
    }

    uint64_t up_to(uint64_t n) { return rnd() % (n + 1); }
    bool chance(int percent) { return int(rnd() % 100) < percent; }

    void add_server(ServerID id, Members members)
    {
        Server& s = servers[id];
        s.id = id;
        s.lost = members.voters.empty();        // as Group::open() says of one that joins
        s.disk.kept.members = {{0, std::move(members)}};
        open(s);
    }

    void open(Server& s)
    {
        Disk& d = s.disk;
        s.memory = d;
        s.applied = d.state;
        s.writing.clear();
        s.reads.clear();
        Opening o;
        o.id = s.id;
        o.kept = d.kept;
        o.begin = d.begin;
        o.begin_term = d.begin_term;
        o.end = d.end();
        o.applied = d.state;
        o.lost = s.lost;
        o.number = ++openings * 1000 + s.id;
        o.seed = rnd();
        s.core.emplace(std::move(o), set.params);
        s.yields = false;
        s.memory.kept = s.core->kept();         // without what is before the log's beginning
        after(s);
    }

    // What the core says is done, and the laws looked at.
    void after(Server& s)
    {
        Core& core = *s.core;
        Output out = core.take();
        for (Write& w: out.writes) {
            if (w.cut_from && w.cut_from < s.memory.end()) cuts_back++;
            if (w.kept) {
                const Kept& last = s.memory.kept;
                need(w.promise || (w.kept->term == last.term && w.kept->vote == last.vote &&
                                   w.kept->members.back() == last.members.back()), "RC4: a write that may not be lost is not said to be one");
            }
            s.memory.perform(w);
            trace(s.id, ": write ", w.number, " cut ", w.cut_from, " restart ", w.restart ? w.state_index : 0, " add ", w.first, "+", w.count,
                  w.kept ? " " + text(*w.kept) : "");
            if (w.restart) s.applied = w.state_index;
            s.writing.push_back(std::move(w));
        }
        need(core.begin() == s.memory.begin && core.end() == s.memory.end(), "the log is another one than the core's");
        need(core.kept() == s.memory.kept, "the core has kept something back");
        for (uint64_t i = core.begin(); i < core.end(); i++) {
            need(core.term_of(i) == s.memory.at(i).term, "server ", s.id, ": entry ", i, " is of another term");
        }

        if (core.role() == Role::LEADER) {
            auto [it, fresh] = leaders.try_emplace(core.term(), s.id);
            need(it->second == s.id, "RC1: ", it->second, " and ", s.id, " lead in term ", core.term());
            if (fresh) {
                elections++;
                const auto was = hands.find(core.term() - 1);
                led_after += was != hands.end() && was->second == s.id;
                trace(s.id, ": leads in term ", core.term(), ", its log ends at ", core.end() - 1);
                need(core.end() >= truth.size(), "RC3: leader ", s.id, " has entries up to ", core.end() - 1, ", ",
                     truth.size() - 1, " are confirmed");
                for (uint64_t i = core.begin(); i < truth.size(); i++) {
                    need(s.memory.at(i) == truth[i], "RC3: leader ", s.id, " has another entry ", i);
                }
            }
        }
        for (uint64_t i = s.memory.begin; i <= core.confirmed(); i++) {
            if (i == truth.size()) {
                truth.push_back(s.memory.at(i));
                trace(s.id, ": confirmed ", i);
            }
            need(i < truth.size() && s.memory.at(i) == truth[i], "RC2: server ", s.id, " has another entry ", i);
        }
        need(core.confirmed() < truth.size(), "RC2: confirmed from nowhere");
        need(out.apply >= s.applied, "applied goes back");
        need(out.apply < s.disk.end() || out.apply <= s.applied, "RC4: entry ", out.apply, " is to be applied and not on the disk");
        s.applied = out.apply;

        if (s.reads_term != core.term() || core.role() != Role::LEADER) s.reads.clear();
        s.reads_term = core.term();
        for (const Read& r: out.reads) {
            auto it = s.reads.find(r.ticket);
            if (it == s.reads.end()) continue;
            need(r.index >= it->second, "RC5: a read at ", r.index, ", confirmed were ", it->second);
            s.reads.erase(it);
            reads_answered++;
        }
        for (Message& m: out.messages) {
            check_promise(s, m);
            send(s, std::move(m));
        }
        for (ServerID to: out.states) {
            std::optional<uint64_t> sent;               // it may be lost on its way all the same
            if (chance(80)) {
                const uint64_t at = s.memory.begin - 1 + up_to(s.applied + 1 - s.memory.begin);
                Message m = value_or_throw(core.state_message(to, at));
                need(at == 0 || (at < truth.size() && truth[at].term == m.index_term), "a state of the wrong term");
                send(s, std::move(m));
                states++;
                if (chance(80)) sent = at;
            }
            core.state_sent(to, sent);
        }
    }

    // RC4.
    void check_promise(const Server& s, const Message& m)
    {
        const Kept& kept = s.disk.kept;
        const bool asks = m.kind == Kind::PRE_VOTE || (m.kind == Kind::PRE_VOTE_ANSWER && m.yes);
        need(asks || kept.term >= m.term, "RC4: server ", s.id, " says term ", m.term, ", on its disk is ", kept.term);
        if (m.kind == Kind::VOTE_ANSWER && m.yes && kept.term == m.term) {
            need(kept.vote == m.to, "RC4: a vote that is not on the disk");
        }
        if (m.kind == Kind::VOTE && kept.term == m.term) {
            need(kept.vote == s.id, "RC4: its own vote is not on the disk");
        }
        if (m.kind == Kind::ENTRIES_ANSWER && m.yes && s.core->term() == m.term) {
            need(s.disk.end() > m.index, "RC4: server ", s.id, " confirms ", m.index, ", its disk ends at ", s.disk.end());
        }
    }

    void send(Server& s, Message m)
    {
        limit.sent();
        if (m.kind == Kind::ENTRIES && m.count) {
            auto data = std::make_shared<Batch>();
            for (uint64_t i = m.index + 1; i <= m.index + m.count; i++) data->push_back(s.memory.at(i));
            m.data = std::move(data);
        }
        if (cut.contains({m.from, m.to}) || chance(set.lose)) return;
        if (chance(set.twice)) network.push_back({m});
        network.push_back({std::move(m)});
    }

    void deliver(size_t n)
    {
        Message m = std::move(network[n].message);
        network.erase(network.begin() + std::ptrdiff_t(n));
        auto it = servers.find(m.to);
        if (it == servers.end() || !it->second.up() || cut.contains({m.from, m.to})) return;
        trace(m.from, " -> ", m.to, ": kind ", int(m.kind), " term ", m.term, " index ", m.index, "/", m.index_term, " +", m.count,
              " yes ", m.yes, " whole ", m.whole);
        value_or_throw(it->second.core->step(m));
        after(it->second);
    }

    // On the disk, and the core knows or does not (it is about to crash).
    void finish_write(Server& s, bool tell)
    {
        Write w = std::move(s.writing.front());
        s.writing.pop_front();
        if (w.promise) s.before.reset();
        else s.before = s.disk;
        s.before_told = tell;
        s.disk.perform(w);
        s.lost = false;
        if (tell) {
            s.core->written(w.number);
            after(s);
            trace(s.id, ": written ", w.number);
            if (s.core->whole() && s.disk.kept.whole) s.hurt = false;
        }
    }

    void write_of(Server& s) {
        while (!s.writing.empty()) finish_write(s, true);
    }

    // One server at a time may lose what it confirmed.
    bool may_hurt(const Server& s) const
    {
        const auto alone = [](const Kept& k) {
            return std::ranges::any_of(k.members, [](const MembersAt& c) { return c.members.voters.size() == 1; });
        };
        return set.damage && std::ranges::none_of(servers, [&](const auto& p) {
            return (p.second.hurt && p.first != s.id) || alone(p.second.disk.kept) || alone(p.second.memory.kept);
        });
    }

    void crash(Server& s)
    {
        for (uint64_t n = up_to(s.writing.size()); n && !s.writing.empty(); n--) finish_write(s, false);
        s.core.reset();
        s.writing.clear();
        bool& lost = s.lost;
        const uint64_t what = rnd() % 10;
        if (what < 4 && s.before && (!s.before_told ? set.torn : may_hurt(s))) {
            // The last write is not there. Nobody can tell whether it was confirmed.
            if (s.before->end() > s.before->state && s.before->state >= s.disk.state) {
                s.hurt = s.hurt || s.before_told;
                s.disk = *s.before;
                lost = true;
                torn++;
            }
        }
        else if (what < 6 && may_hurt(s)) {
            Disk& d = s.disk;
            if (chance(30)) {
                d.log.clear();
                d.begin = d.state + 1;
                d.begin_term = d.state_term;
            }
            else {
                d.log.resize(d.log.size() - up_to(d.end() - d.state - 1));
            }
            s.hurt = lost = true;
            damaged++;
        }
        s.before.reset();
        trace(s.id, ": crashed, its log ends at ", s.disk.end() - 1, lost ? ", lost some" : "", s.hurt ? ", hurt" : "", " ", text(s.disk.kept));
    }
    Server& any() { return std::next(servers.begin(), std::ptrdiff_t(rnd() % servers.size()))->second; }

    Server* a_leader()
    {
        std::vector<Server*> all;
        for (auto& [id, s]: servers) {
            if (s.up() && s.core->role() == Role::LEADER) all.push_back(&s);
        }
        return all.empty() ? nullptr : all[rnd() % all.size()];
    }

    void propose(Server& s, uint64_t count)
    {
        auto data = std::make_shared<Batch>();
        for (uint64_t i = 0; i < count; i++) data->push_back({0, next_id++});
        value_or_throw(s.core->propose(count, data));
        after(s);
    }

    void hand_over(Server& s)
    {
        const ServerID to = any().id;
        const bool could = s.core->lacks(to).has_value();
        const auto st = s.core->hand_over(to);
        need(bool(st) == could, "handing over to ", to);
        if (!st) return;
        need(!s.core->propose(1, {}), "an entry of one that hands over");
        handed++;
        hands[s.core->term()] = to;
        after(s);
    }

    void point(Server& s)
    {
        // The state's point: what it applied is on the log's disk.
        if (s.applied > s.disk.state && s.applied < s.disk.end() && s.applied >= s.disk.begin && s.writing.empty()) {
            s.disk.state = s.memory.state = s.applied;
            s.disk.state_term = s.memory.state_term = s.disk.at(s.applied).term;
            if (s.before) s.before.reset();
        }
    }

    void change(Server& leader)
    {
        const Members& now = leader.core->members();
        const ServerID id = 1 + rnd() % 6;
        const uint64_t what = rnd() % 3;
        if (what == 0 && !now.has(id)) {
            if (!servers.contains(id)) add_server(id, {});
            if (leader.core->change(Change::ADD_LEARNER, id)) members_changed++;
        }
        else if (what == 1) {
            if (leader.core->change(Change::MAKE_VOTER, id)) members_changed++;
        }
        else if (now.voters.size() + now.learners.size() > 2 || chance(20)) {
            if (leader.core->change(Change::REMOVE, id)) members_changed++;
        }
        after(leader);
    }

    void random_step()
    {
        const uint64_t what = chance(set.wild) ? 930 + rnd() % 70 : rnd() % 1000;
        if (what < 400) {
            if (!network.empty()) deliver(rnd() % std::min<size_t>(network.size(), 12));
        }
        else if (what < 560) {
            Server& s = any();
            if (s.up()) {
                s.core->tick();
                after(s);
            }
        }
        else if (what < 760) {
            Server& s = any();
            for (uint64_t n = 1 + up_to(2); n && s.up() && !s.writing.empty(); n--) finish_write(s, true);
        }
        else if (what < 860) {
            Server* const s = a_leader();
            if (s && !s->core->hands_to()) {
                if (chance(set.hands)) hand_over(*s);
                else propose(*s, 1 + up_to(3));
            }
        }
        else if (what < 890) {
            if (Server* s = a_leader()) {
                s->reads_term = s->core->term();
                const uint64_t ticket = value_or_throw(s->core->read());
                s->reads[ticket] = truth.size() - 1;
                after(*s);
            }
        }
        else if (what < 930) {
            Server& s = any();
            if (s.up()) point(s);
        }
        else if (what < 945) {
            Server& s = any();
            if (set.drops && s.up() && s.writing.empty() && s.disk.state >= s.disk.begin) {
                const uint64_t to = s.disk.begin + up_to(s.disk.state + 1 - s.disk.begin);
                s.core->dropped(to);
                s.disk.drop_before(to);
                s.memory.drop_before(to);
                // The lists that go with the entries are written some day.
                s.memory.kept = s.core->kept();
                s.before.reset();
                after(s);
            }
        }
        else if (what < 960) {
            Server& s = any();
            if (set.yields && s.up() && chance(60)) {
                s.core->yield();
                s.yields = true;
                yields++;
                after(s);
            }
            else if (set.crashes) {
                if (s.up()) crash(s);
                else open(s);
            }
        }
        else if (what < 980) {
            Server& s = any();
            if (!s.up()) open(s);
        }
        else if (what < 990) {
            if (set.cuts) {
                if (chance(40)) {
                    cut.clear();
                }
                else {
                    const ServerID a = any().id, b = any().id;
                    cut.insert({a, b});
                    if (chance(70)) cut.insert({b, a});
                }
            }
        }
        else if (set.changes) {
            if (Server* s = a_leader()) change(*s);
        }
    }

    // All is well from now on, and time passes.
    void round()
    {
        for (auto& [id, s]: servers) {
            if (!s.up()) open(s);
            s.core->tick();
            after(s);
        }
        for (int hop = 0; hop < 6; hop++) {
            for (auto& [id, s]: servers) {
                while (!s.writing.empty()) finish_write(s, true);
            }
            std::vector<Packet> now;
            std::swap(now, network);
            for (Packet& p: now) {
                network.insert(network.begin(), std::move(p));
                deliver(0);
            }
        }
    }

    Server* agreed_leader()
    {
        Server* best = nullptr;
        for (auto& [id, s]: servers) {
            if (s.up() && s.core->role() == Role::LEADER && (!best || s.core->term() > best->core->term())) best = &s;
        }
        return best;
    }

    // RC6.
    void heal()
    {
        cut.clear();
        set.lose = set.twice = 0;
        set.crashes = false;
        for (auto& [id, s]: servers) {
            if (!s.yields || !s.up()) continue;
            crash(s);                                   // maybe all of them: nobody would lead
            open(s);
        }
        uint64_t target = 0;
        // One that is far behind may get an entry a round.
        uint64_t longest = 0;
        for (auto& [id, server]: servers) longest = std::max(longest, server.disk.end());
        for (uint64_t n = 0; n < 400 + longest; n++)
        {
            round();
            Server* leader = agreed_leader();
            if (!leader || leader->core->hands_to()) continue;
            if (!target) {
                propose(*leader, 1);
                target = next_id - 1;
            }
            const Members& now = leader->core->members();
            bool all = true;
            for (auto& [id, s]: servers) {
                if (!now.has(id)) continue;
                all = all && s.applied + 1 >= leader->core->end() &&
                      s.core->whole() && s.core->leader() == leader->id;
            }
            if (all && truth.back().id != target && n % 50 == 49) target = 0;       // it went with its leader
            if (all && std::ranges::find(truth, target, &Entry::id) != truth.end()) return;
        }
        std::ostringstream out;
        for (auto& [id, s]: servers) {
            out << "\n  " << id << ": role " << int(s.core->role()) << " term " << s.core->term() << " leader " << s.core->leader()
                << " log " << s.core->begin() << ".." << s.core->end() - 1 << " confirmed " << s.core->confirmed()
                << " applied " << s.applied << " whole " << s.core->whole() << " voters";
            for (ServerID v: s.core->members().voters) out << " " << v;
            out << " learners";
            for (ServerID v: s.core->members().learners) out << " " << v;
        }
        need(false, "RC6: no progress", out.str());
    }
};

Settings settings(uint64_t seed)
{
    std::mt19937_64 rnd(seed * 7919);
    Settings s;
    s.servers = 1 + rnd() % 5;
    s.params.window = 1 + rnd() % 5;
    s.params.near = rnd() % 5;
    const uint64_t fit = 1 + rnd() % 5;
    s.params.fit = [fit](uint64_t from, uint64_t to) { return std::min(to, from + fit); };
    s.lose = int(rnd() % 20);
    s.twice = int(rnd() % 20);
    s.crashes = rnd() % 5;
    s.torn = rnd() % 3;
    s.damage = rnd() % 2;
    s.cuts = rnd() % 4;
    s.changes = rnd() % 3;
    s.drops = rnd() % 3;
    s.wild = rnd() % 3 ? 0 : int(rnd() % 30);
    s.steps = 500 + int(rnd() % 4000);
    s.yields = rnd() % 4 == 0;
    s.hands = rnd() % 2 ? 20 + int(rnd() % 60) : 0;
    return s;
}

}

TEST_CASE("core: random schedules", "[replication]")
{
    uint64_t elections = 0, damaged = 0, torn = 0, states = 0, changed = 0, reads = 0, confirmed = 0, cuts = 0, yields = 0, handed = 0, led_after = 0;
    for (uint64_t seed: seeds(2500))
    {
        INFO("seed " << seed);
        std::string error;
        try {
            World w(seed, settings(seed));
            for (int n = 0; n < w.set.steps; n++) w.random_step();
            w.heal();
            elections += w.elections;
            damaged += w.damaged;
            torn += w.torn;
            states += w.states;
            changed += w.members_changed;
            reads += w.reads_answered;
            confirmed += w.truth.size();
            cuts += w.cuts_back;
            yields += w.yields;
            handed += w.handed;
            led_after += w.led_after;
        }
        catch (const std::exception& e) {
            error = e.what();
        }
        REQUIRE(error == "");
    }
    if (std::getenv("MEMORIA_TEST_SEED")) return;
    // The schedules do what they are for.
    CAPTURE(elections, damaged, torn, states, changed, reads, confirmed, cuts, yields, handed, led_after);
    CHECK(handed > 1000);
    CHECK(led_after > 300);
    CHECK(yields > 5000);
    CHECK(elections > 5000);
    CHECK(damaged > 1000);
    CHECK(torn > 500);
    CHECK(states > 500);
    CHECK(changed > 500);
    CHECK(reads > 5000);
    CHECK(confirmed > 50000);
    CHECK(cuts > 150);
}

namespace {

Settings calm(size_t servers)
{
    Settings s;
    s.servers = servers;
    s.lose = s.twice = 0;
    return s;
}

Server& leader_of(World& w)
{
    for (int n = 0; n < 100 && !w.agreed_leader(); n++) w.round();
    Server* s = w.agreed_leader();
    REQUIRE(s);
    w.round();
    return *s;
}

void cut_off(World& w, ServerID id)
{
    for (auto& [other, s]: w.servers) {
        if (other != id) {
            w.cut.insert({id, other});
            w.cut.insert({other, id});
        }
    }
}

template <typename T>
bool fails(const Expected<T>& r, ErrorCode code, const char* text)
{
    if (r) return false;
    INFO(r.error().message());
    CHECK(std::string(r.error().message()).find(text) != std::string::npos);
    return has_error_code(r.error(), code);
}

}

// RC7, and a leader that nobody hears gives up.
TEST_CASE("core: a server that was cut off", "[replication]")
{
    for (uint64_t seed: seeds(50))
    {
        INFO("seed " << seed);
        World w(seed, calm(3));
        Server& leader = leader_of(w);
        const uint64_t term = leader.core->term();
        const ServerID away = leader.id % 3 + 1;
        CHECK(w.elections == 1);
        // Nobody asks for votes while the leader is heard.
        for (int n = 0; n < 200; n++) {
            w.round();
            for (auto& [id, s]: w.servers) CHECK(s.core->role() == (id == leader.id ? Role::LEADER : Role::FOLLOWER));
        }
        // One does not hear it, and asks a server that does.
        w.cut.insert({leader.id, away});
        for (int n = 0; n < 100; n++) w.round();
        CHECK(w.servers[away].core->role() == Role::PRE_CANDIDATE);
        CHECK(leader.core->role() == Role::LEADER);
        CHECK(leader.core->term() == term);

        cut_off(w, away);
        for (int n = 0; n < 100; n++) w.round();
        CHECK(w.servers[away].core->role() == Role::PRE_CANDIDATE);
        CHECK(w.servers[away].core->term() == term);
        w.cut.clear();
        for (int n = 0; n < 100; n++) w.round();
        CHECK(leader.core->role() == Role::LEADER);
        CHECK(leader.core->term() == term);
        CHECK(w.servers[away].core->leader() == leader.id);

        cut_off(w, leader.id);
        w.propose(leader, 3);
        const uint64_t ticket = value_or_throw(leader.core->read());
        leader.reads[ticket] = 0;
        const uint64_t before = w.reads_answered;
        for (int n = 0; n < 100; n++) w.round();
        CHECK(leader.core->role() != Role::LEADER);
        CHECK(leader.core->end() == leader.core->confirmed() + 4);
        CHECK(w.reads_answered == before);
        Server& next = leader_of(w);
        CHECK(next.id != leader.id);
        CHECK(next.core->term() > term);
        CHECK(fails(leader.core->propose(1, {}), ErrorCode::REFUSED, "does not lead the group"));
        CHECK(fails(leader.core->read(), ErrorCode::REFUSED, "does not lead the group"));
        // Its three entries go.
        w.cut.clear();
        for (int n = 0; n < 30; n++) w.round();
        CHECK(w.cuts_back == 1);
        CHECK(leader.core->end() == w.agreed_leader()->core->end());
    }
}

// The other one leads at once, with everything, and nobody is asked before.
TEST_CASE("core: a leader hands over", "[replication]")
{
    for (uint64_t seed: seeds(20))
    {
        INFO("seed " << seed);
        World w(seed, calm(3));
        Server& leader = leader_of(w);
        const ServerID to = leader.id % 3 + 1;
        const uint64_t term = leader.core->term();
        for (auto& [id, s]: w.servers) CHECK(s.core->lacks(id % 3 + 1).has_value() == (id == leader.id));
        CHECK(fails(w.servers[to].core->hand_over(leader.id), ErrorCode::REFUSED, "does not lead the group"));
        CHECK(fails(leader.core->hand_over(leader.id), ErrorCode::INVALID_ARGUMENT, "is no voter that could lead"));
        CHECK(fails(leader.core->hand_over(4), ErrorCode::INVALID_ARGUMENT, "is no voter that could lead"));

        w.propose(leader, 3);
        CHECK(leader.core->lacks(to) == 3);
        const uint64_t last = leader.core->end() - 1;
        value_or_throw(leader.core->hand_over(to));
        w.after(leader);
        CHECK(leader.core->hands_to() == to);
        CHECK(fails(leader.core->propose(1, {}), ErrorCode::CONFLICT, "hands the group over to server"));
        CHECK(fails(leader.core->change(Change::REMOVE, to), ErrorCode::CONFLICT, "hands the group over to server"));
        CHECK(fails(leader.core->hand_over(to % 3 + 1), ErrorCode::CONFLICT, "hands the group over to server"));
        w.round();
        w.round();
        Server& next = w.servers[to];
        CHECK(next.core->role() == Role::LEADER);
        CHECK(next.core->term() == term + 1);
        CHECK(next.core->confirmed() == last + 1);
        CHECK(leader.core->hands_to() == 0);
        CHECK(leader.core->leader() == to);
        CHECK(w.elections == 2);
        // And back.
        w.round();
        value_or_throw(next.core->hand_over(leader.id));
        w.after(next);
        for (int n = 0; n < 2; n++) w.round();
        CHECK(leader.core->role() == Role::LEADER);
        CHECK(leader.core->hands_to() == 0);
        CHECK(leader.core->propose(1, {}).has_value());
        CHECK(w.elections == 3);
    }
}

TEST_CASE("core: a leader hands over to one that does not lead then", "[replication]")
{
    World w(1, calm(3));
    Server& leader = leader_of(w);
    const ServerID to = leader.id % 3 + 1;
    Server& next = w.servers[to];

    // It hears nothing.
    w.cut.insert({leader.id, to});
    w.propose(leader, 1);
    value_or_throw(leader.core->hand_over(to));
    for (const Message& m: leader.core->take().messages) CHECK(m.kind != Kind::LEAD_NOW);       // it lacks an entry
    for (int n = 0; n < 9; n++) w.round();
    CHECK(leader.core->hands_to() == to);
    w.round();
    CHECK(leader.core->hands_to() == 0);
    CHECK(leader.core->role() == Role::LEADER);
    CHECK(w.elections == 1);
    w.propose(leader, 1);

    // The first LEAD_NOW is lost, and it has everything.
    w.cut.clear();
    for (int n = 0; n < 5; n++) w.round();
    REQUIRE(leader.core->lacks(to) == 0);
    value_or_throw(leader.core->hand_over(to));
    std::vector<Message> lost;
    for (const Message& m: leader.core->take().messages) {
        CHECK(m.kind == Kind::LEAD_NOW);
        CHECK(m.to == to);
        lost.push_back(m);
    }
    REQUIRE(lost.size() == 1);
    for (int n = 0; n < 3; n++) w.round();
    CHECK(next.core->role() == Role::LEADER);
    CHECK(w.elections == 2);

    // It comes when all that is over, and when there are more entries.
    value_or_throw(next.core->step(lost[0]));
    w.after(next);
    CHECK(next.core->role() == Role::LEADER);
    value_or_throw(next.core->hand_over(leader.id));
    Message late;
    for (const Message& m: next.core->take().messages) late = m;
    REQUIRE(late.kind == Kind::LEAD_NOW);
    w.cut.insert({to, leader.id});
    for (int n = 0; n < 10; n++) w.round();
    REQUIRE(next.core->hands_to() == 0);
    w.cut.clear();
    w.propose(next, 1);
    for (int n = 0; n < 5; n++) w.round();
    REQUIRE(leader.core->end() == next.core->end());
    value_or_throw(leader.core->step(late));
    w.after(leader);
    for (int n = 0; n < 5; n++) w.round();
    CHECK(next.core->role() == Role::LEADER);
    CHECK(w.elections == 2);

    // One that can do nothing as the leader says so, and does not ask for votes when it is told to.
    leader.core->yield();
    for (int n = 0; n < 2; n++) w.round();
    CHECK_FALSE(next.core->lacks(leader.id).has_value());
    CHECK(fails(next.core->hand_over(leader.id), ErrorCode::INVALID_ARGUMENT, "is no voter that could lead"));
    late.index = next.core->end() - 1;
    value_or_throw(leader.core->step(late));
    w.after(leader);
    for (int n = 0; n < 5; n++) w.round();
    CHECK(next.core->role() == Role::LEADER);
    CHECK(w.elections == 2);
}

// Two are told to lead, one after the other, and ask for votes in the same term. The one that loses follows the other.
TEST_CASE("core: a leader hands over to one server, and then to another one", "[replication]")
{
    World w(1, calm(3));
    Server& leader = leader_of(w);
    const uint64_t term = leader.core->term();
    std::vector<Message> told;
    for (const ServerID to: {leader.id % 3 + 1, (leader.id + 1) % 3 + 1}) {
        value_or_throw(leader.core->hand_over(to));
        for (const Message& m: leader.core->take().messages) told.push_back(m);
        for (int n = 0; n < 10; n++) {
            leader.core->tick();
            (void)leader.core->take();
        }
        REQUIRE(leader.core->hands_to() == 0);
    }
    REQUIRE(told.size() == 2);
    for (const Message& m: told) {
        REQUIRE(m.kind == Kind::LEAD_NOW);
        value_or_throw(w.servers[m.to].core->step(m));
        CHECK(w.servers[m.to].core->role() == Role::CANDIDATE);
        CHECK(w.servers[m.to].core->term() == term + 1);
        CHECK(w.servers[m.to].core->leader() == 0);
    }
    for (const Message& m: told) w.after(w.servers[m.to]);
    for (int n = 0; n < 40; n++) w.round();
    CHECK(w.agreed_leader());
}

// It may lack what it had confirmed, and would need the votes of all.
TEST_CASE("core: a leader does not hand over to a server that lost entries", "[replication]")
{
    World w(1, calm(3));
    Server& leader = leader_of(w);
    const ServerID to = leader.id % 3 + 1;
    Server& hurt = w.servers[to];
    w.propose(leader, 3);
    for (int n = 0; n < 5; n++) w.round();
    REQUIRE(leader.core->lacks(to) == 0);
    hurt.core.reset();
    hurt.disk.log.resize(hurt.disk.log.size() - 2);
    hurt.hurt = hurt.lost = true;
    w.open(hurt);
    w.write_of(hurt);                                           // an answer waits for that
    REQUIRE_FALSE(hurt.core->whole());
    for (int n = 0; n < 20 && leader.core->lacks(to) == 0; n++) {
        leader.core->tick();
        for (const Message& m: leader.core->take().messages) {
            if (m.to != to) continue;
            value_or_throw(hurt.core->step(m));
            for (const Message& a: hurt.core->take().messages) value_or_throw(leader.core->step(a));
        }
    }
    REQUIRE(leader.core->role() == Role::LEADER);
    CHECK_FALSE(leader.core->lacks(to).has_value());
    CHECK(fails(leader.core->hand_over(to), ErrorCode::INVALID_ARGUMENT, "is no voter that could lead"));
}

// It has no vote, and is told to lead all the same.
TEST_CASE("core: a learner is not to lead", "[replication]")
{
    World w(1, calm(3));
    Server& leader = leader_of(w);
    w.add_server(4, {});
    value_or_throw(leader.core->change(Change::ADD_LEARNER, 4));
    w.after(leader);
    for (int n = 0; n < 5; n++) w.round();
    CHECK_FALSE(leader.core->lacks(4).has_value());
    CHECK(fails(leader.core->hand_over(4), ErrorCode::INVALID_ARGUMENT, "is no voter that could lead"));
    Server& learner = w.servers[4];
    REQUIRE(learner.core->end() == leader.core->end());
    Message m;
    m.kind = Kind::LEAD_NOW;
    m.from = leader.id;
    m.to = 4;
    m.term = leader.core->term();
    m.index = leader.core->end() - 1;
    value_or_throw(learner.core->step(m));
    w.after(learner);
    CHECK(learner.core->role() == Role::FOLLOWER);
    CHECK(learner.core->term() == leader.core->term());
}

TEST_CASE("core: a group of one", "[replication]")
{
    World w(1, calm(1));
    Server& s = w.servers[1];
    CHECK(s.core->role() == Role::CANDIDATE);
    w.finish_write(s, true);
    CHECK(s.core->role() == Role::LEADER);          // with no tick
    w.propose(s, 5);
    CHECK(s.core->confirmed() == 0);
    CHECK(s.applied == 0);
    w.finish_write(s, true);
    CHECK(s.applied == 1);
    w.finish_write(s, true);
    CHECK(s.applied == 6);
    s.reads_term = s.core->term();
    s.reads[value_or_throw(s.core->read())] = 6;
    w.after(s);
    CHECK(w.reads_answered == 1);
    CHECK(fails(s.core->change(Change::REMOVE, 1), ErrorCode::INVALID_ARGUMENT, "the only voter"));
}

TEST_CASE("core: members come and go", "[replication]")
{
    Settings set = calm(1);
    set.params.near = 2;
    World w(1, set);
    Server& one = leader_of(w);
    w.propose(one, 20);
    w.round();
    w.point(one);
    one.core->dropped(15);
    one.disk.drop_before(15);
    one.memory.drop_before(15);
    one.memory.kept = one.core->kept();

    CHECK(fails(one.core->change(Change::MAKE_VOTER, 2), ErrorCode::INVALID_ARGUMENT, "not a learner"));
    CHECK(fails(one.core->change(Change::REMOVE, 2), ErrorCode::INVALID_ARGUMENT, "not a member"));
    CHECK(fails(one.core->change(Change::ADD_LEARNER, 1), ErrorCode::INVALID_ARGUMENT, "a member already"));
    w.add_server(2, {});
    CHECK(value_or_throw(one.core->change(Change::ADD_LEARNER, 2)) == 22);
    CHECK(fails(one.core->change(Change::ADD_LEARNER, 3), ErrorCode::CONFLICT, "by entry 22 is not confirmed yet"));
    w.after(one);
    w.finish_write(one, true);      // confirmed without the learner
    CHECK(one.core->confirmed() == 22);
    CHECK(fails(one.core->change(Change::MAKE_VOTER, 2), ErrorCode::CONFLICT, "could not lead yet"));
    // It needs a state first, and has the members from it.
    w.point(one);
    one.core->dropped(23);
    one.disk.drop_before(23);
    one.memory.drop_before(23);
    one.memory.kept = one.core->kept();
    for (int n = 0; n < 20; n++) w.round();
    CHECK(w.states >= 1);
    Server& two = w.servers[2];
    CHECK(two.core->begin() == 23);
    CHECK(two.applied == 22);
    CHECK(two.core->members() == Members{{1}, {2}});
    CHECK(value_or_throw(one.core->change(Change::MAKE_VOTER, 2)) == 23);
    w.after(one);
    w.finish_write(one, true);
    CHECK(one.core->confirmed() == 22);             // now both are needed
    w.round();
    CHECK(one.core->confirmed() == 23);

    // One that goes hears of it.
    w.add_server(3, {});
    CHECK(value_or_throw(one.core->change(Change::ADD_LEARNER, 3)) == 24);
    for (int n = 0; n < 20; n++) w.round();
    CHECK(value_or_throw(one.core->change(Change::REMOVE, 3)) == 25);
    for (int n = 0; n < 5; n++) w.round();
    CHECK(w.servers[3].core->confirmed() == 25);
    CHECK_FALSE(w.servers[3].core->members().has(3));

    // The leader goes, the other one leads.
    CHECK(value_or_throw(one.core->change(Change::REMOVE, 1)) == 26);
    w.after(one);
    for (int n = 0; n < 60; n++) w.round();
    CHECK(one.core->role() == Role::FOLLOWER);
    CHECK(two.core->role() == Role::LEADER);
    CHECK(two.core->members() == Members{{2}, {}});
    w.propose(two, 1);
    w.round();
    CHECK(two.core->confirmed() == two.core->end() - 1);
}

// The log has all from the first entry on, and what is before a state is of no use to it. If there is none to be given it gets the entries.
TEST_CASE("core: a new server gets a state first", "[replication]")
{
    const bool given = GENERATE(true, false);
    CAPTURE(given);
    World w(1, calm(1));
    Server& one = leader_of(w);
    w.propose(one, 5);
    w.round();
    w.add_server(2, {});
    CHECK_FALSE(w.servers[2].core->whole());
    value_or_throw(one.core->change(Change::ADD_LEARNER, 2));
    size_t asked = 0, early = 0;
    // As World::after(), and what the leader sends goes there at once.
    const auto go = [&] {
        while (true) {
            for (Server* const s: {&one, &w.servers[2]}) {
                Output out = s->core->take();
                for (Write& x: out.writes) { s->memory.perform(x); s->writing.push_back(std::move(x)); }
                for (const ServerID to: out.states) {
                    asked++;
                    REQUIRE(to == 2);
                    // Its answer says that it is there.
                    if (given) w.network.push_back({value_or_throw(one.core->state_message(2, one.applied))});
                    else one.core->state_sent(2, {});
                }
                for (Message& m: out.messages) {
                    early += m.kind == Kind::ENTRIES && m.count && m.index == 0;
                    if (m.kind == Kind::ENTRIES && m.count) {
                        auto data = std::make_shared<Batch>();
                        for (uint64_t i = m.index + 1; i <= m.index + m.count; i++) data->push_back(s->memory.at(i));
                        m.data = std::move(data);
                    }
                    w.network.push_back({std::move(m)});
                }
                while (!s->writing.empty()) {
                    const Write x = std::move(s->writing.front());
                    s->writing.pop_front();
                    s->disk.perform(x);
                    s->core->written(x.number);
                }
            }
            if (w.network.empty()) return;
            const Message m = std::move(w.network.front().message);
            w.network.erase(w.network.begin());
            value_or_throw(w.servers[m.to].core->step(m));
        }
    };
    go();
    for (int n = 0; n < 10; n++) {
        one.core->tick();
        go();
    }
    CHECK(asked == 1);
    CHECK((early == 0) == given);
    CHECK(w.servers[2].core->end() == one.core->end());
    CHECK(w.servers[2].core->whole());
    value_or_throw(one.core->change(Change::MAKE_VOTER, 2));
}

// One that has had a vote since the group was made, and nothing else yet, has the state from before the first entry.
TEST_CASE("core: a server that never heard anything gets the entries", "[replication]")
{
    World w(1, calm(3));
    cut_off(w, 3);
    Server& first = leader_of(w);
    w.propose(first, 5);
    w.round();
    Server& next = w.servers[3 - first.id];
    value_or_throw(first.core->hand_over(next.id));     // this one does not know what the third server has
    w.after(first);
    for (int n = 0; n < 3; n++) w.round();
    REQUIRE(next.core->role() == Role::LEADER);
    CHECK(w.servers[3].core->end() == 1);
    w.cut.clear();
    for (int n = 0; n < 20; n++) w.round();
    CHECK(w.servers[3].core->end() == w.agreed_leader()->core->end());
    CHECK(w.states == 0);
}

// The leader has not heard yet what a server has when it removes it. It goes on with it till it has that entry, or is silent.
TEST_CASE("core: a server that goes hears of it", "[replication]")
{
    const bool there = GENERATE(true, false);
    CAPTURE(there);
    World w(1, calm(4));
    Server& first = leader_of(w);
    const ServerID to = first.id % 4 + 1, goes = to % 4 + 1;
    Server& next = w.servers[to];
    Server& gone = w.servers[goes];
    w.propose(first, 3);
    w.round();
    w.cut.insert({goes, to});                           // what it answers is lost
    value_or_throw(first.core->hand_over(to));
    w.after(first);
    for (int n = 0; n < 4; n++) w.round();
    REQUIRE(next.core->role() == Role::LEADER);
    w.propose(next, 3);
    for (int n = 0; n < 2; n++) w.round();
    CHECK(gone.core->end() < next.core->end());
    value_or_throw(next.core->change(Change::REMOVE, goes));
    w.after(next);
    for (int n = 0; n < 2; n++) w.round();
    REQUIRE(next.core->confirmed() == next.core->end() - 1);
    CHECK(next.core->members().voters.size() == 3);
    CHECK(gone.core->members().voters.size() == 4);
    if (!there) for (int n = 0; n < 30; n++) w.round();
    w.cut.clear();
    for (int n = 0; n < 10; n++) w.round();
    CHECK(gone.core->members().has(goes) != there);
    // Then it is left alone.
    for (int n = 0; n < 50; n++) w.round();
    CHECK(gone.core->leader() == 0);
    CHECK(next.core->role() == Role::LEADER);
    CHECK(w.states == 0);
}

// A state would be much for one that goes.
// It could lead when it went. What it has now nobody knows.
TEST_CASE("core: a server that goes and comes at once", "[replication]")
{
    World w(1, calm(4));
    Server& leader = leader_of(w);
    const ServerID goes = leader.id % 4 + 1;
    w.propose(leader, 3);
    w.round();
    REQUIRE(leader.core->lacks(goes));
    w.cut.insert({goes, leader.id});
    w.cut.insert({leader.id, goes});
    value_or_throw(leader.core->change(Change::REMOVE, goes));
    w.after(leader);
    w.round();
    REQUIRE(leader.core->confirmed() == leader.core->end() - 1);
    value_or_throw(leader.core->change(Change::ADD_LEARNER, goes));
    w.after(leader);
    w.round();
    REQUIRE(leader.core->confirmed() == leader.core->end() - 1);
    CHECK_FALSE(leader.core->change(Change::MAKE_VOTER, goes));
    w.cut.clear();
    for (int n = 0; n < 30; n++) w.round();
    value_or_throw(leader.core->change(Change::MAKE_VOTER, goes));
}

TEST_CASE("core: a server that goes gets no state", "[replication]")
{
    World w(1, calm(3));
    Server& leader = leader_of(w);
    const ServerID goes = leader.id % 3 + 1;
    w.cut.insert({goes, leader.id});
    w.cut.insert({leader.id, goes});
    for (int i = 0; i < 3; i++) {
        w.propose(leader, 5);
        w.round();
    }
    w.point(leader);
    const uint64_t begin = leader.core->confirmed() + 1;
    leader.core->dropped(begin);
    leader.disk.drop_before(begin);
    leader.memory.drop_before(begin);
    leader.memory.kept = leader.core->kept();
    value_or_throw(leader.core->change(Change::REMOVE, goes));
    w.after(leader);
    w.cut.clear();
    for (int n = 0; n < 60; n++) w.round();
    CHECK(w.states == 0);
    CHECK(w.servers[goes].core->members().has(goes));
    CHECK(w.servers[goes].core->leader() == 0);
    // It comes back, and gets what any other new one gets.
    value_or_throw(leader.core->change(Change::ADD_LEARNER, goes));
    w.after(leader);
    for (int n = 0; n < 60; n++) w.round();
    CHECK(w.states > 0);
    CHECK(w.servers[goes].core->end() == leader.core->end());
}

// A learner that has all entries, and could not lead: its state is of no use yet.
TEST_CASE("core: a vote for a server that could not lead", "[replication]")
{
    World w(1, calm(1));
    Server& one = leader_of(w);
    w.add_server(2, {});
    value_or_throw(one.core->change(Change::ADD_LEARNER, 2));
    w.servers[2].core->yield();
    for (int n = 0; n < 10; n++) w.round();
    CHECK(w.servers[2].core->end() == one.core->end());
    CHECK(fails(one.core->change(Change::MAKE_VOTER, 2), ErrorCode::CONFLICT, "server 2 could not lead yet"));
    w.crash(w.servers[2]);
    w.open(w.servers[2]);
    for (int n = 0; n < 5; n++) w.round();
    value_or_throw(one.core->change(Change::MAKE_VOTER, 2));
    w.after(one);
    for (int n = 0; n < 5; n++) w.round();
    CHECK(one.core->confirmed() == one.core->end() - 1);
}

// The whole group loses its power, and each its last batch.
TEST_CASE("core: a power failure of all", "[replication]")
{
    for (bool all: {true, false})
    {
        World w(3, calm(3));
        Server& leader = leader_of(w);
        w.propose(leader, 3);
        w.round();
        w.round();
        for (auto& [id, s]: w.servers) {
            s.core.reset();
            s.before.reset();
            s.lost = true;
        }
        const uint64_t confirmed = w.truth.size() - 1;
        CHECK(confirmed >= 4);
        // A majority of them is not enough, and no one is asked for less.
        for (ServerID id = 1; id <= (all ? 3 : 2); id++) w.open(w.servers[id]);
        for (int n = 0; n < 100; n++) {
            for (auto& [id, s]: w.servers) {
                if (!s.up()) continue;
                s.core->tick();
                w.after(s);
                while (!s.writing.empty()) w.finish_write(s, true);
            }
            while (!w.network.empty()) w.deliver(0);
        }
        CHECK(bool(w.agreed_leader()) == all);
        for (auto& [id, s]: w.servers) {
            if (s.up()) CHECK(s.core->whole() == all);
        }
    }
}

// Not a crash and not a guess: an error, and the group's log stays.
TEST_CASE("core: messages of no sound group", "[replication]")
{
    World w(5, calm(3));
    Server& leader = leader_of(w);
    w.propose(leader, 3);
    w.round();
    Server& other = w.servers[leader.id % 3 + 1];
    Message m;
    m.kind = Kind::ENTRIES;
    m.from = leader.id;
    m.to = other.id;
    m.term = leader.core->term();
    m.index = 1;
    m.index_term = m.term;
    m.count = 2;
    m.last = 3;
    const Kept kept = other.core->kept();
    CHECK(fails(other.core->step(m), ErrorCode::CORRUPT_DATA, "is not sound"));
    m.terms = {{2, m.term + 1}};
    CHECK(fails(other.core->step(m), ErrorCode::CORRUPT_DATA, "is not sound"));
    m.terms = {{3, m.term}};
    CHECK(fails(other.core->step(m), ErrorCode::CORRUPT_DATA, "is not sound"));
    m.terms = {{2, m.term}};
    m.last = 2;
    CHECK(fails(other.core->step(m), ErrorCode::CORRUPT_DATA, "is not sound"));
    m.last = 3;
    m.from = 6 - leader.id - other.id;
    CHECK(fails(other.core->step(m), ErrorCode::CORRUPT_DATA, "both lead in term"));
    m.to = m.from;
    CHECK(fails(other.core->step(m), ErrorCode::INVALID_ARGUMENT, "a message from"));
    // An entry of another term where one is confirmed.
    m.from = leader.id;
    m.to = other.id;
    m.term += 5;
    m.index = 0;
    m.index_term = 0;
    m.count = 3;
    m.terms = {{1, m.term}};
    CHECK(fails(other.core->step(m), ErrorCode::CORRUPT_DATA, "here it is confirmed"));
    CHECK(other.core->end() == leader.core->end());
}

// RC8.
TEST_CASE("core: the same calls, the same outputs", "[replication]")
{
    for (uint64_t seed: seeds(20)) {
        std::vector<Entry> first;
        for (int run = 0; run < 2; run++) {
            World w(seed, settings(seed));
            for (int n = 0; n < w.set.steps; n++) w.random_step();
            if (run) CHECK(w.truth == first);
            first = w.truth;
        }
    }
}

// Single steps, where chance needs very long ---------------------------------

namespace {

// Only these hear each other from now on, and nothing is under way.
void only(World& w, const std::set<ServerID>& ids)
{
    w.cut.clear();
    w.network.clear();
    for (auto& [a, x]: w.servers) {
        for (auto& [b, y]: w.servers) {
            if (a != b && !(ids.contains(a) && ids.contains(b))) w.cut.insert({a, b});
        }
    }
}

void write_all(World& w)
{
    for (auto& [id, s]: w.servers) {
        while (s.up() && !s.writing.empty()) w.finish_write(s, true);
    }
}

// Without the clock.
void settle(World& w)
{
    for (write_all(w); !w.network.empty(); write_all(w)) w.deliver(0);
}

void restart(World& w, ServerID id)
{
    Server& s = w.servers[id];
    write_all(w);
    s.core.reset();
    w.open(s);
}

// `id` leads by the votes of those it hears; its first entry is with itself alone.
Server& elect(World& w, ServerID id, const std::set<ServerID>& ids)
{
    for (ServerID one: ids) restart(w, one);        // they hear no leader
    only(w, ids);
    Server& s = w.servers[id];
    for (int n = 0; n < 200 && s.core->role() != Role::LEADER; n++) {
        s.core->tick();
        w.after(s);
        for (write_all(w); !w.network.empty() && s.core->role() != Role::LEADER; write_all(w)) w.deliver(0);
    }
    REQUIRE(s.core->role() == Role::LEADER);
    write_all(w);
    w.network.clear();
    return s;
}

Settings one_by_one(size_t servers)
{
    Settings s = calm(servers);
    s.params.window = 1;
    s.params.fit = [](uint64_t from, uint64_t) { return from + 1; };
    return s;
}

void beat(World& w, Server& s)
{
    s.core->tick();
    w.after(s);
}

}

// Figure 8 of the Raft paper: an entry of an older term is on a majority, and
// is not confirmed by that.
TEST_CASE("core: an old entry on a majority", "[replication]")
{
    World w(1, one_by_one(5));
    Server& one = elect(w, 1, {1, 2, 3, 4, 5});
    beat(w, one);
    settle(w);
    CHECK(one.core->confirmed() == 1);
    only(w, {1, 2});
    w.propose(one, 1);
    beat(w, one);
    settle(w);
    CHECK(w.servers[2].disk.end() == 3);

    Server& five = elect(w, 5, {3, 4, 5});
    CHECK(five.disk.at(2).term == five.core->term());

    elect(w, 1, {1, 2, 3});
    beat(w, one);
    Server& three = w.servers[3];
    while (three.disk.end() < 3) {
        REQUIRE_FALSE(w.network.empty());
        w.deliver(0);
        write_all(w);
    }
    for (size_t n = 0; n < w.network.size();) {     // its answer, and nothing to it
        if (w.network[n].message.from == 3) w.deliver(n);
        else if (w.network[n].message.to == 3) w.network.erase(w.network.begin() + std::ptrdiff_t(n));
        else n++;
    }
    CHECK(three.disk.end() == 3);
    CHECK(one.core->confirmed() < 2);               // entry 2 is on 1, 2 and 3

    elect(w, 5, {3, 4, 5});
    beat(w, five);
    settle(w);
    CHECK(five.core->confirmed() >= 3);
    CHECK(w.truth[2].term != 1);
}

// D. Ongaro, "bug in single-server membership changes", 2015: two leaders after
// one another change the members, each from the same ones.
TEST_CASE("core: a change by a leader that has confirmed nothing", "[replication]")
{
    World w(1, one_by_one(4));
    Server& two = elect(w, 2, {1, 2, 3, 4});
    CHECK(fails(two.core->change(Change::REMOVE, 4), ErrorCode::CONFLICT, "nothing of its term is confirmed"));
    beat(w, two);
    settle(w);
    CHECK(two.core->change(Change::REMOVE, 4));
}

// The leader's new members count for what is confirmed when they are on its disk.
TEST_CASE("core: a change that is not on the disk", "[replication]")
{
    World w(1, one_by_one(2));
    Server& one = elect(w, 1, {1, 2});
    beat(w, one);
    settle(w);
    only(w, {1});
    w.propose(one, 3);
    CHECK(value_or_throw(one.core->change(Change::REMOVE, 2)) == 5);
    w.after(one);
    w.finish_write(one, true);
    CHECK(one.disk.end() == 5);
    CHECK(one.core->confirmed() == 1);
    w.finish_write(one, true);
    CHECK(one.core->confirmed() == 5);
}

TEST_CASE("core: a message from before a loss", "[replication]")
{
    World w(1, one_by_one(3));
    Server& one = elect(w, 1, {1, 2, 3});
    beat(w, one);
    settle(w);
    Server& three = w.servers[3];
    beat(w, one);
    std::optional<Message> old;
    for (const Packet& p: w.network) {
        if (p.message.to == 3) old = p.message;
    }
    REQUIRE(old);
    REQUIRE(old->last == 1);
    settle(w);
    w.propose(one, 2);
    beat(w, one);
    settle(w);
    CHECK(three.disk.end() == 4);

    three.core.reset();
    three.disk.log.resize(1);
    three.lost = true;
    w.open(three);
    value_or_throw(three.core->step(*old));
    w.after(three);
    CHECK_FALSE(three.core->whole());               // it has all that this message knows of
    settle(w);
    for (int n = 0; n < 3; n++) {
        beat(w, one);
        settle(w);
    }
    CHECK(three.core->whole());
    CHECK(three.disk.end() == 4);
}

// It comes after the state, whose members are of a later entry than all that it knows of.
TEST_CASE("core: a message from before a state", "[replication]")
{
    Opening o;
    o.id = 3;
    o.kept.members = {{0, {}}};
    o.lost = true;
    o.number = 77;
    Core three(o, {});
    const auto told = [&](const Message& m) {
        value_or_throw(three.step(m));
        for (const Write& w: three.take().writes) three.written(w.number);
    };
    Message early;
    early.kind = Kind::ENTRIES;
    early.from = 1;
    early.to = 3;
    early.term = 5;
    early.index = early.last = 40;
    early.index_term = 5;
    early.opening = 77;
    Message state = early;
    state.kind = Kind::STATE;
    state.index = 50;
    const Members members{{1, 2}, {3}};
    state.members = {{50, members}};
    told(state);
    REQUIRE(three.confirmed() == 50);
    told(early);
    REQUIRE(three.kept().members == state.members);
    CHECK(three.members() == members);
    CHECK(three.begin() == 51);
}

// Who was removed knows that this is confirmed, and refuses, since its log goes further. It is of a term long over, and nobody tells it of another one.
TEST_CASE("core: a server that was removed, and is asked for its vote in a later term", "[replication]")
{
    Opening o;
    o.id = 3;
    o.kept.term = 4;
    o.kept.terms = {{1, 3}};
    o.kept.members = {{0, {{1, 2, 3}, {}}}, {42, {{2, 3}, {}}}};
    o.end = 52;
    o.applied = 40;
    o.lost = true;
    o.number = 77;
    Core three(o, {});
    const auto out = [&] {
        Output now = three.take();
        for (const Write& w: now.writes) three.written(w.number);
        std::vector<Message> all = std::move(now.messages);
        std::ranges::move(three.take().messages, std::back_inserter(all));
        return all;
    };
    std::set<ServerID> asked;
    for (int n = 0; n < 100 && three.role() != Role::PRE_CANDIDATE; n++) {
        three.tick();
        for (const Message& m: out()) asked.insert(m.to);
    }
    CHECK(asked == std::set<ServerID>{1, 2});
    Message yes;
    yes.kind = Kind::PRE_VOTE_ANSWER;
    yes.from = 2;
    yes.to = 3;
    yes.term = 5;
    yes.yes = true;                             // not whole
    yes.index = 40;
    yes.index_term = 3;
    value_or_throw(three.step(yes));
    CHECK(three.role() == Role::PRE_CANDIDATE); // server 1 may have a vote yet
    Message no = yes;
    no.from = 1;
    no.term = 3;
    no.yes = false;
    no.whole = true;
    no.index = 44;
    value_or_throw(three.step(no));
    CHECK(three.confirmed() == 44);
    CHECK(three.role() == Role::CANDIDATE);
}

// The only voter once: it lost the entry that made another one, and does not
// go on alone.
TEST_CASE("core: a loss of a change of the members", "[replication]")
{
    World w(1, one_by_one(1));
    Server& one = leader_of(w);
    w.add_server(2, {});
    CHECK(one.core->change(Change::ADD_LEARNER, 2));
    w.after(one);
    for (int n = 0; n < 10; n++) w.round();
    const uint64_t at = value_or_throw(one.core->change(Change::MAKE_VOTER, 2));
    w.after(one);
    for (int n = 0; n < 10; n++) w.round();
    CHECK(one.core->confirmed() == at);

    only(w, {1});
    one.core.reset();
    one.disk.state = 0;
    one.disk.log.resize(at - 2);
    one.lost = true;
    w.open(one);
    write_all(w);
    for (int n = 0; n < 100; n++) {
        beat(w, one);
        write_all(w);
        CHECK(one.core->role() != Role::LEADER);
    }
    CHECK(one.core->members() == Members{{1, 2}, {}});
    w.cut.clear();
    w.heal();
}

// Its own vote counts when it is on the disk, also where no other is needed.
TEST_CASE("core: the last voter's own vote", "[replication]")
{
    World w(1, one_by_one(2));
    Server& two = elect(w, 2, {1, 2});
    beat(w, two);
    settle(w);
    CHECK(two.core->change(Change::REMOVE, 2));
    w.after(two);
    Server& one = w.servers[1];
    while (one.writing.empty() || one.memory.end() < 3) {
        if (w.network.empty()) beat(w, two);
        else w.deliver(0);
        w.write_of(two);
    }
    only(w, {1});
    while (one.core->role() == Role::FOLLOWER) beat(w, one);
    CHECK(one.core->role() == Role::CANDIDATE);
    while (one.writing.size() > 1) {
        w.finish_write(one, true);
        CHECK(one.core->role() == Role::CANDIDATE);
    }
    w.finish_write(one, true);
    CHECK(one.core->role() == Role::LEADER);
}
