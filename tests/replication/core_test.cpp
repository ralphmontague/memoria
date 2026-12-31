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

// The laws RC1 to RC8 of a group's core (docs/raft-core-design.md), and RL13 of
// its leases (docs/replica-reads-design.md): random schedules over a network and disks that are made here.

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
    uint64_t opening{};
    uint64_t rate{1000}, zero{};        // its clock: of 1000 units of time it counts so many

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
    bool clocks{};              // that run up to a tenth apart
};
constexpr uint64_t TICK = 1000;         // units of time, more or less

class World {
public:
    std::mt19937_64 rnd;
    Settings set;
    std::map<ServerID, Server> servers;
    std::vector<Packet> network;
    test::MessageLimit limit{100'000};
    std::set<std::pair<ServerID, ServerID>> cut;        // from, to

    std::vector<Entry> truth{{}};                       // what is confirmed, by index
    std::vector<uint64_t> known_in{0};                  // the term of who knew that first
    std::map<uint64_t, ServerID> leaders;
    uint64_t next_id{2}, openings{};
    uint64_t elections{}, damaged{}, torn{}, states{}, members_changed{}, reads_answered{}, cuts_back{}, yields{}, handed{}, led_after{};
    std::map<uint64_t, ServerID> hands;                 // who was asked to lead after a term
    uint64_t time{}, leases{};
    std::map<uint64_t, uint64_t> led_from;              // by term: when it had a leader first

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
        if (set.clocks) s.rate = 950 + up_to(100);
        s.zero = up_to(1'000'000) + 1;
        s.lost = members.voters.empty();        // as Group::open() says of one that joins
        s.disk.kept.members = {{0, std::move(members)}};
        open(s);
    }

    static uint64_t clock(const Server& s, uint64_t at) { return s.zero + at * s.rate / 1000; }
    void advance(uint64_t by)
    {
        time += by;
        for (auto& [id, s]: servers) {
            if (s.up()) s.core->clock(clock(s, time));
        }
        // RL13. The last term that had a leader is the one to ask of.
        for (auto& [id, s]: servers) {
            if (!s.up()) continue;
            const uint64_t term = s.core->term();
            if (s.core->leads_until() > clock(s, time)) {
                leases++;
                const auto before = uint64_t(std::ranges::lower_bound(known_in, term) - known_in.begin());
                need(s.core->confirmed() + 1 >= before, "RL13: server ", s.id, " has a lease, and does not know that ", before - 1, " is confirmed");
                need(led_from.rbegin()->first == term, "RL13: server ", s.id, " has a lease of term ", term, ", term ", led_from.rbegin()->first, " has a leader");
            }
            if (const auto next = led_from.upper_bound(term); s.core->proved() && next != led_from.end()) {
                need(s.core->proved() <= clock(s, next->second), "RL13: server ", s.id, " led in term ", term, " when term ", next->first, " had a leader");
            }
        }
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
        o.number = s.opening = ++openings * 1000 + s.id;
        o.seed = rnd();
        o.now = clock(s, time);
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
                led_from[core.term()] = time;
                const auto was = hands.find(core.term() - 1);
                led_after += was != hands.end() && was->second == s.id;
                trace(s.id, ": leads in term ", core.term(), ", its log ends at ", core.end() - 1);
                // Votes may come late, for a term that is over. Such a leader need not know what a later one has confirmed.
                const auto sure = uint64_t(std::ranges::lower_bound(known_in, core.term()) - known_in.begin());
                need(core.end() >= sure, "RC3: leader ", s.id, " has entries up to ", core.end() - 1, ", ",
                     sure - 1, " are confirmed");
                for (uint64_t i = core.begin(); i < sure; i++) {
                    need(s.memory.at(i) == truth[i], "RC3: leader ", s.id, " has another entry ", i);
                }
            }
        }
        for (uint64_t i = s.memory.begin; i <= core.confirmed(); i++) {
            if (i == truth.size()) {
                truth.push_back(s.memory.at(i));
                known_in.push_back(std::max(known_in.back(), core.term()));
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
              " yes ", m.yes, " whole ", m.whole, " round ", m.round, " opening ", m.opening, " at ", time);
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
        // A server's thread may stand still while time goes on.
        advance(rnd() % 500 ? up_to(320 / servers.size()) : up_to(12 * TICK));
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
                if (chance(30)) s->core->tell(any().id);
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
        advance(TICK);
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
    s.clocks = rnd() % 4;
    s.params.patience = s.params.election_ticks * TICK;
    return s;
}

}

TEST_CASE("core: random schedules", "[replication]")
{
    uint64_t elections = 0, damaged = 0, torn = 0, states = 0, changed = 0, reads = 0, confirmed = 0, cuts = 0, yields = 0, handed = 0, led_after = 0, leases = 0;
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
            leases += w.leases;
        }
        catch (const std::exception& e) {
            error = e.what();
        }
        REQUIRE(error == "");
    }
    if (std::getenv("MEMORIA_TEST_SEED")) return;
    // The schedules do what they are for.
    CAPTURE(elections, damaged, torn, states, changed, reads, confirmed, cuts, yields, handed, led_after, leases);
    CHECK(leases > 500'000);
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
    s.params.patience = s.params.election_ticks * TICK;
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

// Servers whose drivers have a clock: a tick comes when it is time, messages take a while, threads stand still, and whoever leads is cut off from some
// of the others again and again. Chance alone hardly ever makes two servers lead at nearly the same time.
class Timed {
public:
    World w;
    explicit Timed(uint64_t seed): w(seed, how(seed)) {}

    void run(uint64_t until)
    {
        while (w.time < until)
        {
            w.advance(1 + w.up_to(150));
            if (w.time >= calm_at) {
                w.cut.clear();
                calm_at = NEVER;
            }
            for (auto& [id, s]: w.servers) {
                if (sleeps(id)) continue;
                if (!s.up()) {
                    w.open(s);
                    ticks[id] = 0;
                }
                if (w.chance(60)) w.write_of(s);
                if (uint64_t& at = ticks[id]; World::clock(s, w.time) >= at) {
                    at = World::clock(s, w.time) + TICK;
                    s.core->tick();
                    w.after(s);
                }
            }
            for (size_t n = 0; n < way.size(); ) {
                if (way[n].at > w.time || sleeps(way[n].message.to)) {
                    n++;
                    continue;
                }
                w.network.assign(1, {std::move(way[n].message)});
                way.erase(way.begin() + std::ptrdiff_t(n));
                w.deliver(0);
                send();
            }
            if (w.chance(8)) event();
            send();
        }
    }

private:
    static constexpr uint64_t NEVER = ~uint64_t{0};
    struct Sent {
        uint64_t at;
        Message message;
    };
    std::vector<Sent> way;
    std::map<ServerID, uint64_t> ticks, wakes;
    uint64_t calm_at{NEVER};

    static Settings how(uint64_t seed)
    {
        Settings s = settings(seed);
        s.servers = 3 + seed % 3;
        s.lose = int(seed % 4);
        s.twice = int(seed % 5);
        s.clocks = s.changes = true;
        s.damage = s.torn = false;
        return s;
    }
    bool sleeps(ServerID id) { return wakes[id] > w.time; }
    void send()
    {
        for (Packet& p: w.network) {
            // Now and then one is late.
            const uint64_t most = w.chance(4) ? 15 * TICK : w.chance(20) ? TICK : TICK / 10;
            way.push_back({w.time + 1 + w.up_to(most), std::move(p.message)});
        }
        w.network.clear();
    }
    void event()
    {
        Server* const l = w.a_leader();
        const uint64_t what = w.up_to(99);
        if (what < 50) {
            if (l && !l->core->hands_to()) w.propose(*l, 1);
        }
        else if (what < 60) {
            Server& s = l && w.chance(50) ? *l : w.any();
            wakes[s.id] = w.time + w.up_to(14 * TICK);
        }
        else if (what < 78) {
            // From some of the others or from all.
            if (!l || calm_at != NEVER) return;
            for (auto& [id, s]: w.servers) {
                if (id == l->id || w.chance(35)) continue;
                w.cut.insert({l->id, id});
                if (w.chance(75)) w.cut.insert({id, l->id});
            }
            calm_at = w.time + w.up_to(40 * TICK);
        }
        else if (what < 90) {
            Server& s = w.any();
            if (!s.up()) return;
            w.crash(s);
            wakes[s.id] = w.time + (w.chance(70) ? w.up_to(TICK) : w.up_to(15 * TICK));
        }
        else if (what < 96) {
            if (l && !l->core->hands_to()) w.hand_over(*l);
        }
        else if (l && w.servers.size() < 6) {
            w.change(*l);
        }
    }
};

}

// RL13.
TEST_CASE("core: leases", "[replication]")
{
    uint64_t elections = 0, leases = 0, handed = 0, confirmed = 0;
    for (uint64_t seed: seeds(1200))
    {
        INFO("seed " << seed);
        std::string error;
        try {
            Timed t(seed);
            t.run(1500 * TICK);
            elections += t.w.elections;
            leases += t.w.leases;
            handed += t.w.led_after;
            confirmed += t.w.truth.size();
        }
        catch (const std::exception& e) {
            error = e.what();
        }
        REQUIRE(error == "");
    }
    if (std::getenv("MEMORIA_TEST_SEED")) return;
    CAPTURE(elections, leases, handed, confirmed);
    CHECK(elections > 15'000);
    CHECK(leases > 3'000'000);
    CHECK(handed > 300);
    CHECK(confirmed > 150'000);
}

// An answer to what a server said when it led before is no answer to what it says now.
TEST_CASE("core: a round of an older term", "[replication]")
{
    World w(1, calm(3));
    Server& leader = leader_of(w);
    Server& other = w.servers[leader.id % 3 + 1];
    for (int n = 0; n < 50; n++) w.round();
    w.advance(TICK);
    leader.core->tick();
    Message old;
    for (Message& m: leader.core->take().messages) {
        if (m.to == other.id) old = std::move(m);
    }
    REQUIRE(old.kind == Kind::ENTRIES);
    REQUIRE(old.round > 50);
    value_or_throw(leader.core->hand_over(other.id));
    w.after(leader);
    for (int n = 0; n < 3; n++) w.round();
    value_or_throw(other.core->hand_over(leader.id));
    w.after(other);
    for (int n = 0; n < 3; n++) w.round();
    REQUIRE(leader.core->role() == Role::LEADER);
    REQUIRE(leader.core->term() == old.term + 2);

    value_or_throw(other.core->step(old));
    std::vector<Message> said = other.core->take().messages;
    REQUIRE(said.size() == 1);
    value_or_throw(leader.core->step(said[0]));
    w.after(leader);
    cut_off(w, leader.id);
    w.network.clear();
    const uint64_t ticket = value_or_throw(leader.core->read());
    CHECK(ticket < old.round);
    CHECK(leader.core->take().reads.empty());
}

// Each of its rules alone.
TEST_CASE("core: what a lease stands on", "[replication]")
{
    World w(1, calm(3));
    Server& leader = leader_of(w);
    Server& a = w.servers[leader.id % 3 + 1];
    Server& b = w.servers[a.id % 3 + 1];
    for (int n = 0; n < 50; n++) w.round();
    const auto now = [&] { return World::clock(leader, w.time); };
    CHECK(leader.core->proved() == now());
    CHECK(leader.core->leads_until() == now() + 9 * TICK);
    CHECK(a.core->proved() == 0);
    CHECK(a.core->leads_until() == 0);

    // Nobody helps another one while it hears the leader, nor when it was opened a moment ago.
    const uint64_t term = leader.core->term();
    const auto asked = [&](Kind kind) {
        Message m;
        m.kind = kind;
        m.from = b.id;
        m.to = a.id;
        m.term = term + 1;
        m.index = b.core->end() - 1;
        m.index_term = term;
        value_or_throw(a.core->step(m));
        Output out = a.core->take();
        if (kind == Kind::VOTE && a.core->term() == term + 1) return true;      // it waits for its disk
        REQUIRE(out.messages.size() == 1);
        return out.messages[0].yes;
    };
    CHECK_FALSE(asked(Kind::PRE_VOTE));
    CHECK_FALSE(asked(Kind::VOTE));
    w.write_of(a);
    a.core.reset();
    w.open(a);
    w.write_of(a);
    CHECK_FALSE(asked(Kind::PRE_VOTE));
    CHECK_FALSE(asked(Kind::VOTE));
    w.advance(10 * TICK - 1);
    CHECK_FALSE(asked(Kind::PRE_VOTE));
    CHECK_FALSE(asked(Kind::VOTE));
    CHECK(a.core->term() == term);
    w.advance(1);
    CHECK(asked(Kind::PRE_VOTE));
    // Nor itself, however many ticks there were.
    for (int n = 0; n < 5; n++) w.round();
    for (int n = 0; n < 50; n++) b.core->tick();
    CHECK(b.core->take().messages.empty());
    CHECK(b.core->role() == Role::FOLLOWER);
    w.advance(10 * TICK);
    b.core->tick();
    CHECK(b.core->role() == Role::PRE_CANDIDATE);
    CHECK(leader.core->leads_until() < now());
    CHECK(leader.core->proved() > 0);
    for (int n = 0; n < 3; n++) w.round();
    CHECK(leader.core->leads_until() > now());

    // One was told to lead, and has not heard of it.
    const auto tell = [&] {
        value_or_throw(leader.core->hand_over(a.id));
        std::vector<Message> told = leader.core->take().messages;
        REQUIRE(told.size() == 1);
        REQUIRE(told[0].kind == Kind::LEAD_NOW);
        CHECK(leader.core->leads_until() == 0);
        CHECK(leader.core->proved() > 0);
        w.cut.insert({leader.id, a.id});
        for (int n = 0; n < 10; n++) w.round();
        CHECK(leader.core->hands_to() == 0);
        CHECK(leader.core->role() == Role::LEADER);
        CHECK(leader.core->leads_until() == 0);         // it may hear of it now
        w.cut.clear();
        for (int n = 0; n < 2; n++) w.round();
        CHECK(leader.core->leads_until() > now());      // and now it does not listen any more
        return told[0];
    };
    value_or_throw(a.core->step(tell()));
    CHECK(a.core->role() == Role::FOLLOWER);
    Message late = tell();
    w.write_of(a);
    a.core.reset();
    w.open(a);
    value_or_throw(a.core->step(late));
    CHECK(a.core->role() == Role::FOLLOWER);
    for (int n = 0; n < 3; n++) w.round();

    // Rounds are of their term: a server that heard many listens to the next leader, who had few.
    value_or_throw(leader.core->hand_over(a.id));
    w.after(leader);
    for (int n = 0; n < 2; n++) w.round();
    REQUIRE(a.core->role() == Role::LEADER);
    CHECK(leader.core->leads_until() == 0);
    CHECK(leader.core->proved() == 0);
    value_or_throw(a.core->hand_over(b.id));
    w.after(a);
    for (int n = 0; n < 2; n++) w.round();
    CHECK(b.core->role() == Role::LEADER);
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
    late.round = 1'000'000;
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
    m.opening = learner.opening;
    m.round = 1'000'000;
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
            w.advance(TICK);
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
        w.advance(TICK);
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
    w.advance(TICK);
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
