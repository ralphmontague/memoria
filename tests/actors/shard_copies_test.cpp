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

// A shard on several servers (docs/shard-copies-design.md, 9), in one process: the time, the network and the disks are the test's.

#include <memoria/actors/shard.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/memoria.hpp>
#include <memoria/replication/core.hpp>
#include <memoria/replication/group.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "../../dsl-engine/actors/lib/turn_log.hpp"

#include "message_limit.hpp"
#include "seeds.hpp"
#include "last_point.hpp"
#include "shard_world.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <set>

#include <unistd.h>

using Catch::Matchers::ContainsSubstring;

namespace {

constexpr uint64_t MARKS = 300'000;             // the actors of another shard that marks go to

using Net = std::vector<replication::Message>;

// A turn as it was given to the server that led.
struct Given {
    std::vector<std::pair<CallFn, std::string>> calls;          // and what each said
    int64_t now{};
    bool opened{};                                              // the first one since the server led
    Shard::Settings settings;
};

struct Server {
    uint64_t id{};
    std::unique_ptr<Power> power;
    std::unique_ptr<Shard> shard;
    std::unique_ptr<Teller::Machine> machine;
    bool given{};                       // the shard was given something that is in no turn yet
    Given next;                         // what it was given since its last turn
    uint64_t entry{};                   // of its last turn
    uint64_t asked{};                   // the mark of the turn whose fate is not known; 0: none
    std::optional<Shard::Round> round;  // whether it leads; what the others had told by then is here when that is known
    uint64_t least{};
    // One that sends something else than it did on the leader, from now on, till it gets the state of another one; and it has done so.
    bool may_differ{}, differs{};
    bool useless{};                     // that was found
};

// All that others may know of a shard.
std::string all_of(Shard& s, const Seen& now)
{
    std::string all = std::format("wake {} following {} from 3 {}\n", s.wake().value_or(-1), s.following(), s.received(3));
    for (const auto& [type, n]: s.types()) all += std::format("{}: {}\n", type, n);
    for (const auto& [kind, type]: s.told()) all += std::format("{} is {}\n", kind, type);
    for (const auto& c: s.callers()) all += std::format("caller {}\n", c);
    for (const auto& [n, t]: now.out) all += std::format("out {} {}\n", n, t);
    for (const auto& [n, t]: now.bad) all += std::format("bad {} {}\n", n, t);
    return all;
}

// Of all servers: what they had to say after each entry, and what ever went out.
struct Truth {
    std::map<uint64_t, std::string> after;
    std::map<uint64_t, std::string> out, bad;
    size_t compared{};
};

struct World {
    Play play;
    std::mt19937_64 dice, luck;
    std::vector<Server> servers;
    Net net;
    test::MessageLimit limit{100'000};
    std::set<std::pair<uint64_t, uint64_t>> parted;             // from, to
    Truth truth;
    bool calm{true};
    int parted_for{};                                           // steps
    // Marks that go out with the turns: of those that were told to be there, and of those that nobody will ever see.
    uint64_t marks{};
    std::set<uint64_t> told, gone;
    std::map<uint64_t, Given> given;                            // by the last mark
    uint64_t wrong{};                                           // a server that does something else with the same entries
    std::vector<uint64_t> strangers{6, actor_of(7, 200'000)};
    size_t turns{}, waited{}, cuts{}, lost{}, there{}, never{}, changes{}, refused_here{}, half{};
    uint64_t led_last{};
    // Whoever calls by numbers, and the last number of each that was tried.
    std::vector<uint64_t> numbers;
    std::map<uint64_t, uint64_t> tried;
    std::array<size_t, 5> found{};                              // by Shard::Call
    size_t answers{}, rounds{};
    uint64_t last_told{};                                       // the last entry whose turn ended at its leader
    uint64_t last_turn{};                                       // the entry of the last turn that was told to be there
    bool states{};                                              // logs keep little, and states go in small pieces
    std::function<void(Shard::Others&)> others;                 // of all servers, instead of what is thrown
    static constexpr std::string_view QUIET = "q@1";
    std::map<uint64_t, int64_t> slow;                           // servers whose clocks are behind so much
    size_t quiet{};
    std::set<uint64_t> quiets;                                  // the marks of turns that have none
    size_t handed{}, led_after{};
    std::pair<uint64_t, size_t> hands{};                        // who was asked to lead, and `changes` then
    size_t replaced{}, lacked{}, useless{};                     // states that came, of them for a server that lacked entries; servers that were found to differ

    size_t first;                                               // the servers that it was made with; the others join
    static constexpr size_t MOST = 8;
    bool moves{};                                               // servers come and go
    size_t came{}, voted{}, went{}, broke_then{};

    World(uint64_t seed, size_t n): play(seed), dice(seed * 3 + 1), luck(seed * 7 + 1), first(n)
    {
        servers.reserve(MOST);                                  // they are not to move
        while (servers.size() < n) comes();
    }
    Server& comes()
    {
        REQUIRE(servers.size() < MOST);
        Server& s = servers.emplace_back();
        s.id = servers.size();
        s.power = std::make_unique<Power>();
        // One that runs a turn of another server does not decide what is refused.
        s.machine = std::make_unique<Teller::Machine>(Teller::Machine{[this](uint64_t, const Entry& e) -> Expected<void> {
            if (refuses ? !refuses(e) : e.again || luck() % 25) return {};
            return make_error(ErrorCode::REFUSED, "too slow at {}", e.time);
        }, {}, [this, &s](const Entry&) {
            // A later turn is known to all that may lead: whoever differs finds that before it leads.
            if (!s.may_differ || !s.shard || s.shard->leads() || s.shard->done() >= last_turn) return false;
            return s.differs = true;
        }});
        must(start(s, true));
        return s;
    }
    static bool among(const std::vector<uint64_t>& all, uint64_t id) { return std::ranges::contains(all, id); }
    // Those that the one that leads knows.
    bool is_in(const Server& s)
    {
        Server* const l = leader();
        return l && (among(l->shard->voters(), s.id) || among(l->shard->learners(), s.id));
    }
    // One comes, or gets a vote, or goes.
    void move(Server& l)
    {
        if (!l.shard->leads() || l.shard->under_way() || l.shard->hands_to()) return;
        const auto voters = l.shard->voters(), learners = l.shard->learners();
        const uint64_t what = pick(3);
        std::optional<std::pair<replication::Change, uint64_t>> change;
        using enum replication::Change;
        if (what == 0 && learners.size() < 2) {
            // The last one that came, if nobody has heard of it yet.
            const bool fresh = servers.size() > first && servers.back().shard->voters().empty() && !among(voters, servers.size()) && !among(learners, servers.size());
            if (!fresh && servers.size() == MOST) return;
            change = {ADD_LEARNER, fresh ? servers.size() : comes().id};
        }
        else if (what == 1 && !learners.empty()) change = {MAKE_VOTER, learners[pick(learners.size())]};
        else if (what == 2 && voters.size() + learners.size() > 2) {
            const uint64_t one = pick(3) || learners.empty() ? voters[pick(voters.size())] : learners[pick(learners.size())];
            if (one != l.id) change = {REMOVE, one};
        }
        if (!change) return;
        const auto st = l.shard->change(change->first, change->second);
        if (st) (change->first == ADD_LEARNER ? came : change->first == REMOVE ? went : voted)++;
        else if (!l.shard->broken().empty()) {
            INFO(st.error().message());
            REQUIRE(l.power->cut());
            broke_then++;
            crash(l);
        }
        else CHECK(error_code(st.error()) == ErrorCode::CONFLICT);
    }
    uint64_t pick(uint64_t n) { return dice() % n; }

    std::function<void(uint64_t, Shard::Settings&)> settings;   // of a server, instead of what is thrown
    std::function<bool(const Entry&)> refuses;                  // a step, instead of chance

    Expected<void> start(Server& s, bool fresh)
    {
        Shard::Settings set;
        set.cache_mb = 8;
        // The leader's count. The rest no actor sees.
        set.turn = 1 + pick(40);
        set.follow = 1 + pick(4);
        set.refused_kept = pick(2) * 5;
        set.callers_kept = std::chrono::milliseconds(12);
        set.keep_entries = 1 + pick(6);
        set.queue_bytes = list_size(pick(5));
        set.loaded = pick(6);
        set.point_bytes = pick(3) ? 1 + pick(4000) : 16 * MB;
        if (settings) settings(s.id, set);
        set.others = Shard::Others{.self = s.id, .servers = {}, .send = [this](replication::Message m) { limit.sent(); net.push_back(std::move(m)); },
                                   .chance = dice()};
        if (states) {
            set.others->keep = 1 + pick(4);
            set.point_bytes = 1 + pick(300);
            set.others->message_bytes = 100 + pick(2000);
        }
        if (others) others(*set.others);
        for (uint64_t id = 1; id <= first; id++) set.others->servers.push_back(id);
        set.others->joins = s.id > first;
        auto shard = open(*s.power, fresh, set, [this, &s, m = s.machine.get()](std::string_view type, uint64_t actor) -> Expected<std::unique_ptr<Body>> {
            if (type[0] == 'x') return make_error(ErrorCode::INVALID_ARGUMENT, "no type {}", type);
            return std::make_unique<Teller>(s.id == wrong ? strangers : play.friends, actor, type, m);
        });
        if (!shard) return std::unexpected(std::move(shard.error()));
        s.shard = std::move(*shard);
        s.given = false;
        s.useless = !s.shard->useless().empty();
        s.next = {.opened = true, .settings = set};
        return {};
    }
    // The power went, and is back; also while the shard is opened.
    void crash(Server& s)
    {
        s.shard.reset();
        while (true) {
            cuts++;
            s.power->back([&] { return pick(3) != 0; });
            s.power->cut_at = calm || pick(3) ? 0 : s.power->operations + 1 + pick(20);
            auto st = start(s, false);
            if (st) break;
            INFO(st.error().message());
            REQUIRE(s.power->cut());
        }
        s.asked = 0;                                            // whoever asked is gone with it
        s.round.reset();
    }
    // The state of another one is there.
    void replace(Server& s)
    {
        replaced++;
        lacked += !s.useless;
        REQUIRE_FALSE(s.shard->broken().empty());
        s.shard.reset();
        s.may_differ = s.differs = false;
        s.asked = 0;
        s.round.reset();
        if (auto st = start(s, false); !st) {
            INFO(st.error().message());
            REQUIRE(s.power->cut());
            crash(s);
        }
        else REQUIRE(s.shard->loss().empty());                  // though the log may end before the state
        REQUIRE(s.shard->useless().empty());
        look(s);
    }

    void look(Server& s)
    {
        // What a body says when it only has its entries once more goes nowhere: a server that leads was not found to differ.
        if (s.shard && s.shard->leads()) s.differs = false;
        if (!s.shard || s.given || s.shard->under_way() || s.differs || s.useless || s.id == wrong) return;
        const Seen now = seen(*s.shard, 0, 0);
        // What once went out is the same everywhere, for ever.
        for (const auto& [n, t]: now.out) REQUIRE(truth.out.try_emplace(n, t).first->second == t);
        for (const auto& [n, t]: now.bad) REQUIRE(truth.bad.try_emplace(n, t).first->second == t);
        const std::string all = all_of(*s.shard, now);
        REQUIRE(s.shard->stuck().empty());
        const auto [it, is_new] = truth.after.try_emplace(s.shard->done(), all);
        INFO("server " << s.id << " after entry " << s.shard->done());
        if (!is_new) {
            truth.compared++;
            REQUIRE(it->second == all);
        }
    }

    // What came of a call that may have ended a turn.
    void after(Server& s, Expected<Shard::Went> went)
    {
        if (!went) {
            INFO(went.error().message());
            REQUIRE(s.power->cut());
            crash(s);
            return;
        }
        if (went->replaced) {
            replace(s);
            return;
        }
        if (!s.useless && !s.shard->useless().empty()) {
            INFO(s.shard->useless());
            REQUIRE((s.differs || s.id == wrong));
            s.useless = true;
            useless++;
        }
        if (went->lost) {
            lost++;
            half += s.asked && s.shard->fate() == Shard::Fate::THERE;       // its steps were done, and what they refused was not confirmed
            s.given = false;
            s.next = {.opened = true, .settings = s.next.settings};
            s.round.reset();
        }
        if (went->turned) {
            REQUIRE(s.shard->fate() == Shard::Fate::THERE);
            turned(s);
        }
        if (s.round && s.shard->leads() && !s.shard->under_way() && s.shard->is_there(*s.round)) {
            REQUIRE(s.shard->done() >= s.least);
            s.round.reset();
            rounds++;
        }
        if (!went->turned && s.asked && !s.shard->under_way()) {
            const auto fate = s.shard->fate();
            if (fate != Shard::Fate::OPEN) {
                (fate == Shard::Fate::THERE ? told : gone).insert(s.asked);
                (fate == Shard::Fate::THERE ? there : never)++;
                if (fate == Shard::Fate::THERE) last_turn = std::max(last_turn, s.entry);
                s.asked = 0;
            }
        }
        if (s.shard->leads() && led_last != s.id) {
            led_after += hands == std::pair(s.id, changes);
            changes++;
            led_last = s.id;
        }
        if (pick(4) == 0 || calm) look(s);
    }
    void turned(Server& s)
    {
        turns++;
        last_told = std::max(last_told, s.shard->done());
        REQUIRE(s.asked);
        told.insert(s.asked);
        last_turn = std::max(last_turn, s.entry);
        s.asked = 0;
        look(s);
        const Seen x = seen(*s.shard, 0, 0);
        if (!x.out.empty()) play.out = x.out.rbegin()->first;
        if (!x.bad.empty()) play.bad = x.bad.rbegin()->first;
    }

    void deliver(size_t n)
    {
        replication::Message m = std::move(net[n]);
        net.erase(net.begin() + ptrdiff_t(n));
        if (!calm && pick(20) == 0) net.push_back(m);
        if (parted.contains({m.from, m.to}) || (!calm && pick(20) == 0)) return;
        Server& to = servers[m.to - 1];
        after(to, to.shard->hear(m));
    }
    void tick(Server& s) { after(s, s.shard->tick()); }

    Server* leader()
    {
        const auto it = std::ranges::find_if(servers, [](const Server& s) { return s.shard->leads(); });
        return it == servers.end() ? nullptr : &*it;
    }

    // Somebody gives a server that thinks it leads something to do.
    void give(Server& s, const std::vector<CallFn>& calls)
    {
        if (!s.shard->leads()) {
            CHECK_THAT(message_of(s.shard->turn(play.now)), ContainsSubstring("does not lead"));
            CHECK_THAT(message_of(s.shard->send(play.all.empty() ? 1 : play.all[0], {})), ContainsSubstring("does not lead"));
            refused_here++;
            return;
        }
        if (s.shard->under_way()) {
            CHECK_THAT(message_of(s.shard->turn(play.now)), ContainsSubstring("is not confirmed yet"));
            return;
        }
        // It leads again, and does not know yet what became of its last turn before.
        if (s.asked) return;
        if (s.shard->hands_to()) {
            CHECK_THAT(message_of(s.shard->turn(play.now)), ContainsSubstring("is to lead the shard"));
            return;
        }
        const auto call = [&](const CallFn& c) { s.next.calls.emplace_back(c, c(*s.shard)); };
        const int64_t now = play.now - slow[s.id];
        // A turn that changes nothing, unless it is the first one that does that. Its log says all of it.
        if (!s.given && s.next.calls.empty() && pick(6) == 0) {
            quiet++;
            s.shard->follow(QUIET);
            s.next.opened = false;
            if (const auto did = s.shard->turn(now); !did) {
                INFO(did.error().message());
                REQUIRE(s.power->cut());
                crash(s);
            }
            else if (s.shard->under_way()) {
                s.asked = ++marks;
                s.entry = s.shard->tried();
                quiets.insert(s.asked);
            }
            return;
        }
        for (const auto& c: calls) call(c);
        for (uint64_t n = pick(8); n; n--) call(by_number());
        const uint64_t mark = ++marks;
        call([mark](Shard& to) { return std::to_string(to.forward(actor_of(6, MARKS + mark), note(mark, 0))); });
        s.given = true;
        if (pick(10) == 0) return;                              // it leaves it there for a while, and the next turn has it too
        s.next.now = now;
        given[mark] = std::exchange(s.next, {.settings = s.next.settings});
        const auto did = s.shard->turn(now);
        if (!did) {
            INFO(did.error().message());
            REQUIRE(s.power->cut());
            crash(s);
            return;
        }
        s.given = false;
        s.asked = mark;
        s.entry = s.shard->tried();
        if (s.shard->under_way()) waited++;
        else turned(s);
    }

    // What was given to it and is in no turn yet is gone then, or is in its next turn if the other one does not lead.
    void hand_over(Server& s)
    {
        const Server& to = servers[pick(servers.size())];
        if (!s.shard->leads() || s.shard->under_way() || s.shard->hands_to() || !s.shard->lacks(to.id, false)) return;
        if (const auto st = s.shard->hand_over(to.id); !st) {
            INFO(st.error().message());
            REQUIRE(s.power->cut());
            crash(s);
            return;
        }
        handed++;
        hands = {to.id, changes};
    }

    CallFn by_number()
    {
        if (numbers.empty() || pick(20) == 0) {
            return [this](Shard& to) {
                const uint64_t n = to.new_caller();
                if (std::ranges::find(numbers, n) == numbers.end()) numbers.push_back(n);
                return std::to_string(n);
            };
        }
        const uint64_t one = numbers[numbers.size() - 1 - pick(std::min<size_t>(numbers.size(), 3))], number = 1 + pick(tried[one] + 3), has = pick(number + 2);
        const auto answer = pick(2) ? note(number, 0) : actors::Bytes();
        return [this, one, number, has, answer](Shard& to) {
            const auto is = to.call(one, number);
            const auto was = to.answer(one, number);
            if (is == Shard::Call::NEXT) to.called(one, number, has, answer);
            if (is == Shard::Call::NEXT) tried[one] = std::max(tried[one], number);
            found[size_t(is)]++;
            answers += is == Shard::Call::DONE && !was.empty();
            return std::format("{} {}", int(is), std::string(was.begin(), was.end()));
        };
    }

    void step()
    {
        const uint64_t what = pick(1000);
        Server& s = servers[pick(servers.size())];
        if (parted_for && --parted_for == 0) parted.clear();
        if (what < 600) {
            if (!net.empty()) deliver(pick(std::min<size_t>(net.size(), 4)));
        }
        else if (what < 880) tick(s);
        else if (what < 970) {
            Server* const l = pick(8) ? leader() : &s;
            if (l && moves && pick(3) == 0) move(*l);
            else if (l && pick(4) == 0) hand_over(*l);
            else if (l) give(*l, l->shard->leads() && !l->shard->under_way() ? play.round() : std::vector<CallFn>());
        }
        else if (what < 980) {
            if (!s.given && !s.shard->under_way()) {
                if (pick(2)) (void)s.shard->look(play.all[pick(play.all.size())], [](Body&) {});
                else if (auto st = s.shard->keep(); !st) {
                    INFO(st.error().message());
                    REQUIRE(s.power->cut());
                    crash(s);
                }
            }
        }
        else if (what < 984 && pick(2)) {
            Server* const l = leader();
            if (l && !l->round) {
                l->least = last_told;
                const auto r = l->shard->ask_round();
                if (r) l->round = *r;
                else crash(*l);
            }
        }
        else if (what < 984) {
            // Mostly the one that leads hears nobody, or nobody hears it, long enough for the others to have another one.
            if (!parted_for) {
                const Server* const l = pick(4) ? leader() : nullptr;
                const uint64_t one = l ? l->id : 1 + pick(servers.size()), how = pick(4);
                for (const Server& o: servers) {
                    if (o.id == one) continue;
                    if (how != 1) parted.emplace(one, o.id);
                    if (how != 2) parted.emplace(o.id, one);
                }
                parted_for = 50 + int(pick(600));
                // One that hears nothing for so many turns lacks what the logs have no more.
                if (states && !l && !servers[one - 1].shard->leads()) {
                    for (uint64_t n = pick(12); n; n--) {
                        Server* const now = leader();
                        if (!now || now->id == one) break;
                        if (!now->shard->under_way()) give(*now, play.round());
                        for (int c = 0; c < 50 && !net.empty(); c++) deliver(0);
                    }
                }
            }
        }
        else if (what < 986 && states) {
            if (!s.shard->leads() && std::ranges::none_of(servers, [](const Server& o) { return o.may_differ || o.useless; })) s.may_differ = true;
        }
        else if (what < 996) s.power->cut_at = s.power->operations + 1 + pick(40);
        else if (what < 998) crash(s);
        else if (pick(3) == 0) {
            net.clear();
            for (Server& o: servers) crash(o);
        }
    }

    // The network and the disks work. Until all have a turn that is begun now.
    void heal()
    {
        calm = true;
        parted.clear();
        parted_for = 0;
        for (Server& s: servers) s.power->cut_at = 0;
        uint64_t mine = 0, target = 0;                          // the turn's mark, and its entry
        for (int n = 0; n < 2000; n++)
        {
            for (Server& s: servers) tick(s);
            for (int c = 0; c < 500 && !net.empty(); c++) deliver(0);
            Server* const l = leader();
            if (!l || l->shard->under_way() || l->shard->hands_to()) continue;
            if (!target && !told.contains(mine)) {
                give(*l, {});
                if (l->asked) mine = l->asked;                  // else it was left there without a turn,
                else if (told.contains(marks)) mine = marks;    // or is over already: the others have no vote
                continue;
            }
            if (!target) target = l->shard->done();
            // Those that follow run it when they have the one after it.
            if (std::ranges::all_of(servers, [&](const Server& s) { return !is_in(s) || (!s.useless && s.shard->done() >= target); })) return;
            give(*l, {});
        }
        for (const Server& s: servers) {
            UNSCOPED_INFO("server " << s.id << ": leader " << s.shard->leader() << ", done " << s.shard->done() << ", useless `" << s.shard->useless() << "`, asked " << s.asked);
        }
        FAIL("no progress");
    }
    std::string bodies(Shard& s)
    {
        std::string all;
        for (const uint64_t n: std::set(play.all.begin(), play.all.end())) {
            (void)s.look(n, [&](Body& x) { const auto& t = static_cast<Teller&>(x); all += std::format("{}: {} {} {}\n", n, t.type, t.hash, t.alarm.value_or(-1)); });
        }
        return all;
    }

    // SC4: one shard without a log is given the turns that are in the log of `s`, as they were given to the servers that led, and refuses what they
    // refused. It has the same after each. How many were compared.
    size_t alone(Server& s)
    {
        Disk disk(*s.power->disks[1]);
        std::vector<uint64_t> all_servers;
        for (uint64_t id = 1; id <= first; id++) all_servers.push_back(id);
        const auto log = must(replication::Log::open(std::make_unique<test::DiskDevice>(disk), false,
                                                     {s.id, replication::Group::first_state({.id = s.id, .voters = all_servers}), 8}));
        REQUIRE(log->begin() == 1);
        std::map<std::pair<uint64_t, uint64_t>, std::string> slow;
        const Teller::Machine machine{[&](uint64_t actor, const Entry& e) -> Expected<void> {
            const auto it = slow.find({number_of(actor), e.number});
            return it == slow.end() ? Expected<void>{} : make_error(ErrorCode::REFUSED, "{}", it->second);
        }, {}};
        const auto dir = std::filesystem::temp_directory_path() / std::format("memoria-actors-copies-{}", ::getpid());
        std::filesystem::remove_all(dir);
        std::unique_ptr<Shard> one;
        size_t same = 0, turns = 0;
        for (uint64_t i = 1; i < log->end(); i++)
        {
            INFO("entry " << i);
            const auto e = must(log->read(i, i + 1));
            if (e->list[0].kind != turn_log::TURN) continue;
            auto t = must(turn_log::Turn::of(e->list[0].bytes));
            uint64_t mark = 0;
            for (turn_log::Call c; t.next(c);) {
                if (c.is == turn_log::Is::FORWARD && shard_of(c.actor) == 6) mark = number_of(c.actor) - MARKS;
            }
            REQUIRE(t.ok());
            Given silent{.now = t.head.now};
            if (!mark) {
                auto again = must(turn_log::Turn::of(e->list[0].bytes));
                for (turn_log::Call c; again.next(c);) silent.opened = silent.opened || c.is == turn_log::Is::OPENED;
                silent.settings.turn = t.head.turn;
                silent.settings.follow = t.head.follow;
                silent.settings.refused_kept = t.head.refused_kept;
                silent.settings.callers_kept = std::chrono::milliseconds(12);
                silent.calls.emplace_back([](Shard& to) { to.follow(QUIET); return std::string(); }, "");
            }
            REQUIRE((!mark || given.contains(mark)));
            const Given& g = mark ? given[mark] : silent;
            // What came of it, maybe of a later leader, whose first entry is before that one; and the entries till the next turn.
            uint64_t after = i, next = i + 1;
            for (; next < log->end(); next++) {
                const auto then = must(log->read(next, next + 1));
                if (then->list[0].kind == turn_log::TURN) break;
                if (then->list[0].kind != turn_log::OUTCOME) continue;
                after = next;
                for (const auto& r: must(turn_log::Outcome::of(then->list[0].bytes)).refused) {
                    if (r.why.contains("too slow")) slow[{r.actor, r.number}] = r.why;
                }
            }
            if (!one || g.opened) {
                one.reset();
                Shard::Settings set;
                set.cache_mb = 8;
                set.durable = false;
                set.turn = g.settings.turn;
                set.follow = g.settings.follow;
                set.refused_kept = g.settings.refused_kept;
                set.callers_kept = g.settings.callers_kept;
                one = must(Shard::open(dir.string(), set, [&](std::string_view type, uint64_t actor) -> Expected<std::unique_ptr<Body>> {
                    if (type[0] == 'x') return make_error(ErrorCode::INVALID_ARGUMENT, "no type {}", type);
                    return std::make_unique<Teller>(play.friends, actor, type, &machine);
                }));
            }
            for (const auto& [c, said]: g.calls) REQUIRE(c(*one) == said);
            must(one->turn(g.now));
            turns++;
            const std::string all = all_of(*one, seen(*one, 0, 0));
            for (auto it = truth.after.lower_bound(after); it != truth.after.end() && it->first < next; ++it) {
                same++;
                REQUIRE(all == it->second);
            }
        }
        REQUIRE(one);
        CHECK(turns >= told.size());
        CHECK(bodies(*one) == bodies(*s.shard));
        one.reset();
        std::filesystem::remove_all(dir);
        return same;
    }
};

}

// SC1, SC3, SC4: whatever happens to the servers and between them.
TEST_CASE("a shard on three servers under cuts and a bad network (SC1, SC3, SC4)", "[shard][copies]")
{
    size_t turns = 0, waited = 0, cuts = 0, lost = 0, there = 0, never = 0, changes = 0, compared = 0, refused = 0, bad = 0, half = 0, alone = 0, answers = 0, rounds = 0, replaced = 0, lacked = 0, useless = 0, handed = 0, led_after = 0, quiet = 0, came = 0, voted = 0, went = 0, broke_then = 0, joined_leads = 0;
    std::array<size_t, 5> found{};
    for (const uint64_t seed: seeds(60))
    {
        INFO("seed " << seed);
        const Flushes flushes(seed % 4 != 0);
        World w(seed, seed % 5 ? 3 : 5);
        if (seed % 3) for (const Server& s: w.servers) w.slow[s.id] = int64_t(w.pick(3) * 200);
        w.states = seed % 2;
        w.moves = seed / 2 % 2;
        if (w.states) for (Server& s: w.servers) w.crash(s);
        w.net.clear();
        // The first actors are known to all before anything happens.
        std::vector<CallFn> first;
        for (int i = 0; i < 6; i++) w.play.make(first, 1);
        for (int n = 0; !w.leader() && n < 1000; n++) {
            for (Server& s: w.servers) w.tick(s);
            while (!w.net.empty()) w.deliver(0);
        }
        REQUIRE(w.leader());
        while (w.told.empty()) {
            if (!w.leader()->shard->under_way()) w.give(*w.leader(), std::exchange(first, {}));
            while (!w.net.empty()) w.deliver(0);
        }
        w.heal();
        w.calm = false;
        for (int n = 1; n <= 3000; n++) {
            w.step();
            if (w.moves && n % 600 == 0) {                      // whoever came has a state now, and may get a vote
                w.heal();
                w.calm = false;
            }
        }
        w.heal();

        // They are at the same entry, or one turn behind.
        for (Server& s: w.servers) w.look(s);
        // One that was told is among what went out, once; one that nobody will see is not.
        std::map<uint64_t, size_t> out;
        for (const auto& [n, t]: w.truth.out) {
            unsigned long long to = 0;
            if (std::sscanf(t.c_str(), "%*s to %llu", &to) == 1 && to != OUTSIDE && shard_of(to) == 6) out[number_of(to) - MARKS]++;
        }
        for (const auto& [mark, n]: out) CHECK(n == 1);
        for (const uint64_t m: w.told) CHECK((out.contains(m) || w.quiets.contains(m)));
        for (const uint64_t m: w.gone) CHECK_FALSE(out.contains(m));
        // The bodies, when all have the same entries.
        std::map<uint64_t, std::string> bodies;
        for (Server& s: w.servers) {
            if (s.useless) continue;                            // it is out, or never was in
            const auto [it, is_new] = bodies.try_emplace(s.shard->done(), w.bodies(*s.shard));
            if (!is_new) CHECK(it->second == w.bodies(*s.shard));
        }
        if (!w.states && w.leader()->id <= w.first) alone += w.alone(*w.leader());
        came += w.came;
        voted += w.voted;
        went += w.went;
        broke_then += w.broke_then;
        joined_leads += w.leader()->id > w.first;
        turns += w.turns;
        waited += w.waited;
        cuts += w.cuts;
        lost += w.lost;
        there += w.there;
        never += w.never;
        changes += w.changes;
        compared += w.truth.compared;
        refused += w.refused_here;
        bad += w.truth.bad.size();
        half += w.half;
        answers += w.answers;
        rounds += w.rounds;
        replaced += w.replaced;
        useless += w.useless;
        lacked += w.lacked;
        handed += w.handed;
        quiet += w.quiet;
        led_after += w.led_after;
        for (size_t i = 0; i < 5; i++) found[i] += w.found[i];
    }
    if (std::getenv("MEMORIA_TEST_SEED")) return;
    CAPTURE(turns, waited, cuts, lost, there, never, changes, compared, refused, bad, half, alone, answers, rounds, found, replaced, lacked, useless, handed, led_after, quiet, came, voted, went, broke_then, joined_leads);
    CHECK(came > 30);
    CHECK(voted > 20);
    CHECK(went > 20);
    CHECK(joined_leads > 3);
    CHECK(quiet > 100);
    CHECK(handed > 100);
    CHECK(led_after > 60);
    CHECK(replaced > 20);
    CHECK(useless > 10);
    CHECK(lacked > 5);
    for (const size_t n: found) CHECK(n > 50);
    CHECK(answers > 100);
    CHECK(rounds > 20);
    CHECK(turns > 400);
    CHECK(waited > 400);
    CHECK(cuts > 500);
    CHECK(lost > 15);
    CHECK(there > 3);
    CHECK(never > 0);
    CHECK(changes > 80);
    CHECK(compared > 10'000);
    CHECK(refused > 400);
    CHECK(bad > 400);
    CHECK(half > 0);
    CHECK(alone > 200);
}

namespace {

// A world of three with a leader, and turns that the test gives.
struct Few {
    World w;
    Server* l{};
    Server* other{};
    uint64_t actor{};

    explicit Few(const std::function<void(uint64_t, Shard::Settings&)>& settings = {}): w(1, 3)
    {
        w.settings = settings;
        if (settings) for (Server& s: w.servers) w.crash(s);
        w.net.clear();
        w.strangers = {actor_of(7, 200'000)};
        w.refuses = [](const Entry&) { return false; };
        lead();
        other = &w.servers[l->id % 3];
        turn([&](Shard& s) { actor = must(s.make("t@1")); w.play.friends = {actor}; w.play.all = {actor}; });
    }
    void lead()
    {
        for (int n = 0; !w.leader() && n < 1000; n++) ticks(1);
        l = w.leader();
        REQUIRE(l);
    }
    void deliver() { while (!w.net.empty()) w.deliver(0); }
    void ticks(int n) { for (; n; n--) { for (Server& s: w.servers) w.tick(s); deliver(); } }
    void turn(const std::function<void(Shard&)>& gives)
    {
        gives(*l->shard);
        l->asked = ++w.marks;
        w.play.now++;
        w.given[l->asked].now = w.play.now;
        must(l->shard->turn(w.play.now));
        l->entry = l->shard->tried();
        deliver();
        REQUIRE_FALSE(l->shard->under_way());
    }
    void send(uint64_t hops, uint64_t is) { turn([&](Shard& s) { must(s.send(actor, note(hops, is))); }); }
    // A turn that sends something and refuses something, and that all have run.
    void send_refused()
    {
        w.refuses = [](const Entry& e) { return std::ranges::equal(e.bytes, note(0, 9)); };
        turn([&](Shard& s) {
            must(s.send(actor, note(3, 5)));
            must(s.send(actor, note(0, 9)));
        });
        ticks(3);
    }
    void same()
    {
        for (int i = 0; i < 3; i++) send(0, 5);
        ticks(2);
        for (Server& s: w.servers) {
            CHECK(s.shard->useless().empty());
            CHECK(s.shard->done() + 1 >= l->shard->done());
            w.look(s);
        }
        // The two that follow are at the same entry.
        const std::string bodies = w.bodies(*w.servers[l->id % 3].shard);
        CHECK(bodies == w.bodies(*w.servers[(l->id + 1) % 3].shard));
        send(0, 5);
        CHECK(l->shard->leads());
    }
};

}

// SC6: a server whose actors do something else is found with the next entry, and the others go on. It gets the leader's state then.
TEST_CASE("a server that does something else with a turn gets the leader's state (SC6)", "[shard][copies]")
{
    Few f;
    World& w = f.w;
    Server& other = *f.other;
    w.wrong = other.id;
    other.shard.reset();
    must(w.start(other, false));                                // its actors have other friends now
    f.send(0, 5);
    f.send(0, 6);                                               // so far they do the same
    f.send(3, 5);                                               // here it sends to somebody else
    // It runs that when it knows that the next turn is confirmed, which it hears with the one after.
    f.send(0, 5);
    CHECK(other.shard->useless().empty());
    f.send(0, 5);
    CHECK_THAT(other.shard->useless(), ContainsSubstring("made something else here"));
    CHECK(other.shard->broken().empty());
    CHECK_FALSE(other.shard->leads());
    CHECK(other.shard->leader() == f.l->id);
    CHECK_THAT(message_of(other.shard->look(f.actor, [](Body&) {})), ContainsSubstring("is of no use on this server"));
    must(other.shard->keep());
    // Also when it is opened again. It does not ask when it is told not to.
    w.crash(other);
    CHECK_THAT(other.shard->useless(), ContainsSubstring("made something else here"));
    other.shard->ask_for_state(false);
    f.ticks(40);
    CHECK(w.replaced == 0);
    f.send(0, 5);
    // With the state it goes on, as long as it does the same.
    other.shard->ask_for_state(true);
    f.ticks(12);
    CHECK(w.replaced == 1);
    CHECK(other.shard->useless().empty());
    CHECK(other.shard->done() == f.l->shard->done());
    other.shard->ask_for_state(true);                           // nothing is wrong
    f.ticks(12);
    CHECK(w.replaced == 1);
    f.send(3, 5);
    for (int i = 0; i < 3; i++) f.send(0, 5);
    CHECK_THAT(other.shard->useless(), ContainsSubstring("made something else here"));
    CHECK(f.l->shard->leads());
    for (const Server& s: w.servers) CHECK(s.shard->broken().empty());
    // The right program.
    w.wrong = 0;
    f.ticks(12);
    CHECK(w.replaced == 2);
    f.same();
}

// A turn that refused something is run when what it refused is confirmed, and maybe before there is another turn, which would say what it made. What the store
// has of it then is found later, though the power went before that.
TEST_CASE("a server that did something else before it was opened again", "[shard][copies]")
{
    Few f([](uint64_t, Shard::Settings& s) { s.point_bytes = 1; });          // each commit is on the disk
    Server& other = *f.other;
    f.w.wrong = other.id;
    f.w.crash(other);
    f.send_refused();
    REQUIRE(other.shard->useless().empty());
    REQUIRE(other.shard->done() == f.l->shard->done());
    REQUIRE(seen(*other.shard, 0, 0).out != seen(*f.l->shard, 0, 0).out);
    f.w.wrong = 0;
    other.differs = true;
    f.w.crash(other);
    CHECK(other.shard->useless().empty());
    for (int i = 0; i < 3; i++) f.send(0, 5);
    CHECK_THAT(other.shard->useless(), ContainsSubstring("the turn before it made something else here"));
    f.ticks(12);
    f.same();
}

namespace {

// A record of the list with a row of this actor.
actors::Bytes bad_row(uint64_t actor)
{
    PackWriter w;
    w.number(number_of(actor));
    w.number(0);
    w.text("\x01\xff");
    return std::move(w.out);
}

}

// A row that can't be read: found at an open, or when it is wanted. Also on the server that leads.
TEST_CASE("a server with a damaged state gets another one", "[shard][copies]")
{
    const std::vector<uint8_t> bad{0xff};
    enum Where { ROWS, ROW_IN_LIST, LIST };
    for (const auto& [leads, where]: {std::pair(false, ROWS), {true, ROWS}, {false, ROW_IN_LIST}, {true, ROW_IN_LIST}, {false, LIST}, {true, LIST}})
    {
        INFO("leads " << leads << ", where " << int(where));
        Few f([where](uint64_t, Shard::Settings& s) { s.point_bytes = 1; s.queue_bytes = where == ROWS ? 0 : 64 * MB; });
        for (int i = 0; i < 3; i++) f.send(1, 5);
        Server& s = leads ? *f.l : *f.other;
        s.shard.reset();
        if (where == ROWS) write_row(std::make_unique<Wired>(*s.power, 0), 1, number_of(f.actor), 0, bad);
        else write_record(std::make_unique<Wired>(*s.power, 0), where == LIST ? bad : bad_row(f.actor));
        s.asked = 0;
        must(f.w.start(s, false));
        CHECK_FALSE(s.shard->useless().empty());
        CHECK_FALSE(s.shard->leads());
        f.lead();
        CHECK(f.l != &s);
        f.ticks(12);
        CHECK(f.w.replaced == 1);
        f.same();
    }
}

// The shard's own row says which entry the state has. Without it nothing here can be told.
TEST_CASE("a damaged own row is an error with others too", "[shard][copies]")
{
    const std::vector<uint8_t> bad{4, 0xff};
    Few f;
    f.other->shard.reset();
    write_row(std::make_unique<Wired>(*f.other->power, 0), 1, 2, 0, bad);
    CHECK_THAT(message_of(f.w.start(*f.other, false)), ContainsSubstring("own row"));
}

namespace {

// One that nobody hears and that hears nobody, or none.
void part(World& w, const Server* one)
{
    w.parted.clear();
    for (const Server& o: w.servers) if (one && o.id != one->id) w.parted.insert({{one->id, o.id}, {o.id, one->id}});
}
Server& elect(World& w, const Server* not_this)
{
    for (int n = 0; n < 1000; n++) {
        for (Server& s: w.servers) w.tick(s);
        while (!w.net.empty()) w.deliver(0);
        for (Server& s: w.servers) if (&s != not_this && s.shard->leads()) return s;
    }
    FAIL("nobody leads");
    return w.servers[0];
}
// How often the shard has sent this to a shard that never takes it.
constexpr uint64_t OURS = actor_of(6, MARKS - 1);
size_t ours_in(Shard& s)
{
    size_t n = 0;
    for (const auto& [number, t]: seen(s, 0, 0).out) n += t.contains(std::format(" to {} ", OURS));
    return n;
}

}

namespace {

constexpr auto EACH_ON_DISK = [](uint64_t, Shard::Settings& s) { s.point_bytes = 1; };

// Nothing that was not flushed is there when the power is back.
void cut_now(World& w, Server& s)
{
    s.power->cut_at = s.power->operations + 1;
    s.shard.reset();
    s.power->back([] { return false; });
    s.asked = 0;
    must(w.start(s, false));
}

// All goes on, and what `one` hears it hears here, till it fails or has another state. `change`: a message before it is heard.
Expected<Shard::Went> hear_here(World& w, Server& one, const std::function<void(replication::Message&)>& change = {})
{
    for (int n = 0; n < 300; n++) {
        for (Server& s: w.servers) {
            if (&s != &one) { w.tick(s); continue; }
            auto went = s.shard->tick();
            if (!went || went->replaced) return went;
        }
        while (!w.net.empty()) {
            if (w.net[0].to != one.id) { w.deliver(0); continue; }
            replication::Message m = std::move(w.net[0]);
            w.net.erase(w.net.begin());
            if (change) change(m);
            auto went = one.shard->hear(m);
            if (!went || went->replaced) return went;
        }
    }
    FAIL("nothing came");
    return Shard::Went{};
}

// The servers' logs keep little, and one of them lacks more than that.
struct Lacking: Few {
    Server* third{};
    explicit Lacking(const std::function<void(Shard::Others&)>& others, int turns = 10, const std::function<void(Lacking&)>& last = {}): Few(EACH_ON_DISK)
    {
        w.others = others;
        for (Server& s: w.servers) w.crash(s);
        w.net.clear();
        lead();
        other = &w.servers[l->id % 3];
        third = &w.servers[(l->id + 1) % 3];
        send(0, 5);
        part(w, third);
        for (int i = 0; i < turns; i++) send(1, 5);
        if (last) last(*this);
        part(w, nullptr);
        w.net.clear();
        REQUIRE(w.lacked == 0);
    }
};

}

// That a state is of no use is on the disk before anything else is done.
TEST_CASE("a power cut after a state was found to be of no use", "[shard][copies]")
{
    Few f(EACH_ON_DISK);
    World& w = f.w;
    Server& other = *f.other;
    w.wrong = other.id;
    w.crash(other);
    f.send(3, 5);
    f.send(0, 5);
    REQUIRE(other.shard->useless().empty());
    f.send(0, 5);
    const std::string why = other.shard->useless();
    REQUIRE_THAT(why, ContainsSubstring("made something else here"));
    w.wrong = 0;
    cut_now(w, other);
    CHECK(other.shard->useless() == why);
    // Nothing is written of it from now on.
    const uint64_t operations = other.power->operations;
    must(other.shard->keep());
    CHECK(other.power->operations == operations);
    f.ticks(12);
    CHECK(w.replaced == 1);
    f.same();
}

// The third server lacks entries that the log has no more, and the one that led is gone. So the one that is elected can't have its first entry
// confirmed, and must give its state before that.
TEST_CASE("a new leader gives its state before it is sure of it", "[shard][copies]")
{
    const auto few = [](Shard::Others& o) { o.keep = 1; };
    {
        Lacking f(few);
        part(f.w, f.l);
        Server& now = elect(f.w, f.l);
        CHECK(&now == f.other);
        CHECK(f.w.lacked == 1);
        CHECK(f.w.useless == 0);
        part(f.w, nullptr);
        f.l = &now;
        f.ticks(30);
        f.lead();
        f.same();
    }
    // One whose last turn was wrong has the turn that says so, and gives nothing.
    {
        Lacking f(few, 10, [](Lacking& x) {
            for (int i = 0; i < 3; i++) x.send(0, 5);
            x.w.wrong = x.other->id;
            x.w.crash(*x.other);
            x.w.net.clear();
            x.ticks(3);
            REQUIRE(x.w.leader() == x.l);
            x.send_refused();
            x.send(0, 5);
            REQUIRE(x.other->shard->useless().empty());
            REQUIRE(seen(*x.other->shard, 0, 0).out != seen(*x.l->shard, 0, 0).out);
            x.other->differs = true;
            x.w.wrong = 0;
        });
        World& w = f.w;
        part(w, f.l);
        size_t pieces = 0, asked = 0;
        for (int i = 0; i < 300; i++) {
            for (Server& s: w.servers) w.tick(s);
            while (!w.net.empty()) {
                pieces += w.net[0].kind == replication::Message::Kind::PIECE;
                asked += w.net[0].kind == replication::Message::Kind::VOTE && w.net[0].from == f.other->id;
                w.deliver(0);
            }
        }
        CHECK(asked);
        CHECK(pieces == 0);
        CHECK(w.replaced == 0);
        // The right one is back.
        part(w, nullptr);
        for (int i = 0; i < 300 && !(w.replaced == 2 && w.leader()); i++) f.ticks(1);
        CHECK(w.lacked == 1);
        CHECK(w.replaced == 2);
        f.lead();
        f.same();
    }
}

TEST_CASE("the pieces of a state have the size that is asked for", "[shard][copies]")
{
    constexpr size_t PIECE = 500, ROW = 400;                    // no row here is larger
    Lacking f([](Shard::Others& o) { o.keep = 1; o.message_bytes = PIECE; }, 10, [](Lacking& x) {
        for (int i = 0; i < 80; i++) x.turn([](Shard& s) { must(s.make("t@1")); });
    });
    std::map<uint64_t, size_t> sizes;
    auto went = hear_here(f.w, *f.third, [&](const replication::Message& m) {
        if (m.kind == replication::Message::Kind::PIECE) sizes[m.round] = static_cast<const replication::Entries*>(m.data.get())->list.at(0).bytes.size();
    });
    REQUIRE(must(std::move(went)).replaced);
    f.w.replace(*f.third);
    REQUIRE(sizes.size() > 5);
    const uint64_t last = sizes.rbegin()->first;
    CHECK(sizes[last] == 0);                                    // it says that all are there
    for (const auto& [n, size]: sizes) {
        INFO("piece " << n << " of " << last);
        if (n + 1 < last) CHECK(size >= PIECE);
        CHECK(size < PIECE + ROW);
    }
    f.same();
}

TEST_CASE("a state that is not of the entry that it is said to be", "[shard][copies]")
{
    Lacking f([](Shard::Others& o) { o.keep = 1; });
    Server& s = *f.third;
    const uint64_t last = s.shard->last();
    const auto went = hear_here(f.w, s, [&](replication::Message& m) { if (m.kind == replication::Message::Kind::PIECE) m.index++; });
    REQUIRE_FALSE(went);
    CHECK(error_code(went.error()) == ErrorCode::CORRUPT_DATA);
    CHECK_THAT(message_of(went), ContainsSubstring("is not of the entry"));
    // What it had is as it was.
    s.shard.reset();
    must(f.w.start(s, false));
    CHECK(s.shard->last() == last);
    CHECK(s.shard->useless().empty());
    f.ticks(12);
    CHECK(f.w.lacked == 1);
    f.same();
}

namespace {

// How many the shard's store has. The shard is opened again.
size_t containers(World& w, Server& s)
{
    s.shard.reset();
    const auto store = open_oltp_store(std::make_unique<Wired>(*s.power, 0), SWMRParams());
    const size_t n = store->open()->container_names().size();
    store->close();
    s.asked = 0;
    must(w.start(s, false));
    return n;
}

}

// The leader begins anew when it hears nothing for long, and what came before that goes.
TEST_CASE("states that do not come to their end leave nothing", "[shard][copies]")
{
    Lacking f([](Shard::Others& o) { o.keep = 1; o.message_bytes = 500; }, 10, [](Lacking& x) {
        for (int i = 0; i < 80; i++) x.turn([](Shard& s) { must(s.make("t@1")); });
    });
    World& w = f.w;
    Server& s = *f.third;
    std::set<uint64_t> begun;
    for (int n = 0, more = 5; more; n++) {                      // ticks in which those before the last go
        REQUIRE(n < 1000);
        more -= begun.size() == 3;
        for (Server& o: w.servers) must(o.shard->tick());
        while (!w.net.empty()) {
            replication::Message& m = w.net[0];
            if (m.kind == replication::Message::Kind::PIECE && m.round <= 3) begun.insert(m.opening);
            if (m.kind == replication::Message::Kind::PIECE && m.round > 3) w.net.erase(w.net.begin());
            else w.deliver(0);
        }
    }
    CHECK(w.replaced == 0);
    CHECK(containers(w, s) == 8);                               // its own, and the last ones that came
    CHECK(s.shard->stats().leftover == 4);
    // Those are known since it was opened, and are not to be removed twice.
    REQUIRE(must(hear_here(w, s)).replaced);
    w.replace(s);
    f.deliver();
    f.ticks(12);
    CHECK(s.shard->stats().leftover == 0);
    CHECK(containers(w, s) == 4);
    CHECK(w.lacked == 1);
    f.same();
}

// What it had before goes in parts, after the new state is in its place: gigabytes at once would hold up all shards of the thread.
TEST_CASE("what a server had before a state came goes in parts", "[shard][copies]")
{
    constexpr size_t MANY = 60'000;
    Lacking f([](Shard::Others& o) { o.keep = 1; }, 10, [](Lacking& x) {
        x.turn([](Shard& s) { for (size_t i = 0; i < MANY; i++) must(s.make("t@1")); });
        x.send(1, 5);
        x.send(1, 5);
    });
    World& w = f.w;
    Server& s = *f.third;
    const auto left = [&] { return s.shard->stats().leftover; };
    const auto another = [&] {
        f.ticks(4);                                             // the leader hears that the state before is there, and keeps no more entries for it
        part(w, &s);
        // The log lets go of whole blocks, and entries are small here.
        const auto begin = [&] { return f.l->shard->done() - f.l->shard->stats().logged; };
        const uint64_t all = f.l->shard->done();
        for (int i = 0; begin() <= all; i++) { REQUIRE(i < 1000); f.send(1, 5); }
        part(w, nullptr);
        w.net.clear();
        const uint64_t lacked = w.lacked;
        REQUIRE(must(hear_here(w, s)).replaced);
        w.replace(s);
        f.deliver();
        CHECK(w.lacked == lacked + 1);
        CHECK(s.shard->useless().empty());
    };
    const auto names = [&] { return containers(w, s); };
    const auto ticks = [&] {
        int n = 0;
        for (; left() && n < 100; n++) must(s.shard->tick());
        w.net.clear();
        return n;
    };
    another();                                                  // it had little
    CHECK(left() == 4);
    CHECK(names() == 8);
    ticks();
    CHECK(left() == 0);
    cut_now(w, s);                                              // it is on the disk
    CHECK(left() == 0);
    CHECK(names() == 4);

    another();
    CHECK(left() == 4);
    const int n = ticks();
    CHECK(n > 4);                                               // one for each of the four, and more for the actors
    CHECK(n < 20);                                              // and not 60: the parts grow
    CHECK(names() == 4);

    // They get smaller while the disk is slow.
    another();
    cut_now(w, s);                                              // its cache is empty
    s.power->pause = std::chrono::milliseconds(35);
    for (int i = 0; i < 4; i++) must(s.shard->tick());
    s.power->pause = {};
    CHECK(left() >= 1);
    CHECK(left() <= 2);                                         // the queue may take two
    CHECK(ticks() > n);
    CHECK(names() == 4);

    // The power goes in the middle.
    another();
    for (int i = 0; i < 5; i++) must(s.shard->tick());
    w.net.clear();
    CHECK(left() > 0);
    cut_now(w, s);
    CHECK(left() == 4);
    f.send(1, 5);
    // Another state comes in the middle.
    another();
    CHECK(left() > 4);
    CHECK(ticks() > 4);
    CHECK(names() == 4);

    // A part that can't be read goes with the whole, and what can't go stays till the next open. The shard does not care.
    another();
    cut_now(w, s);
    s.power->bad_reads = 1;
    must(s.shard->tick());
    CHECK(s.power->bad_reads == 0);
    CHECK(left() == 3);
    CHECK(names() == 7);
    another();
    cut_now(w, s);
    const uint64_t had = left();
    s.power->bad_reads = 1000;
    must(s.shard->tick());
    CHECK(s.power->bad_reads < 1000);
    s.power->bad_reads = 0;
    CHECK(left() == had - 1);
    ticks();
    CHECK(names() > 4);
    ticks();
    CHECK(names() == 4);
    f.same();
}

// The store's last point is not whole, and it opens at the one before. The log begins after the state that came, so that one must have it too.
TEST_CASE("the last point after a state came is damaged", "[shard][copies]")
{
    if (std::getenv("MEMORIA_SWMR_SINGLE_FLUSH")) SKIP("the environment says how many flushes there are");
    Lacking f([](Shard::Others& o) { o.keep = 1; });
    Server& s = *f.third;
    const uint64_t before = s.shard->done();
    REQUIRE(must(hear_here(f.w, s)).replaced);
    s.power->cut_at = s.power->operations + 1;                  // it is not closed
    s.shard.reset();
    s.power->back([] { return false; });
    test::DiskDevice device(*s.power->disks[0]);
    memoria::tests::LastPoint point(device);
    REQUIRE(point.kind == memoria::tests::LastPoint::Kind::UNFLUSHED);
    REQUIRE(point.size() > 0);
    point.damage_all();
    must(f.w.start(s, false));
    CHECK(s.shard->useless().empty());
    CHECK(s.shard->done() > before + 10);
    f.same();
}

// What a leader can't read the others can. None of its actors stops for that, and one of the others leads.
TEST_CASE("a leader finds something that it can't read", "[shard][copies]")
{
    enum What { IN_A_TURN, LOOK, READ, READ_LIST, SEND, SEND_MEANWHILE };
    for (const What what: {IN_A_TURN, LOOK, READ, READ_LIST, SEND, SEND_MEANWHILE})
    {
        INFO("what " << int(what));
        Few f([what](uint64_t, Shard::Settings& s) {
            s.point_bytes = 1;
            s.loaded = 0;
            s.queue_bytes = 0;
            if (what == READ_LIST) {                            // no state has what was taken
                s.cache_mb = 1;
                s.loaded = s.keep_entries = 1000;
                s.keep_bytes = s.queue_bytes = 64 * MB;
            }
        });
        World& w = f.w;
        std::vector<uint64_t> large;
        for (int i = 0; i < 3; i++) f.send(1, 5);
        if (what == READ_LIST) {                                // the first ones are not in the cache when the whole list was read
            f.turn([&](Shard& s) { for (int i = 0; i < 4; i++) large.push_back(must(s.make("t@1"))); });
            for (int i = 0; i < 12; i++) f.turn([&](Shard& s) { auto big = note(0, 5); big.resize(300'000); must(s.send(large[size_t(i) % 4], std::move(big))); });
        }
        for (int i = 0; i < 4; i++) f.turn([](Shard& s) { s.forward(actor_of(6, MARKS), note(0, 5)); });      // no states are read for these
        f.ticks(3);
        Server& s = *f.l;
        s.shard.reset();
        const auto write = [&](uint64_t which, uint64_t hi, uint64_t lo, const std::vector<uint8_t>& bytes) {
            write_row(std::make_unique<Wired>(*s.power, 0), which, hi, lo, bytes);
        };
        if (what >= SEND) write(2, number_of(f.actor), 1'000'000, {0xff});
        // The queues or the states are in several blocks then, and the root alone is read when the shard is opened.
        else if (what != READ_LIST) for (int i = 0; i < 40; i++) write(what == READ ? 2 : 3, (what == READ ? 1'000 : 1'000'000) + i, 0, std::vector<uint8_t>(2'000));
        must(w.start(s, false));
        w.net.clear();
        for (int i = 0; i < 100 && !s.shard->leads(); i++) {
            if (Server* const l = w.leader()) w.crash(*l);      // till this one is elected
            for (int n = 0; n < 1000 && !w.leader(); n++) f.ticks(1);
        }
        REQUIRE(s.shard->leads());
        const size_t lost = w.lost;
        s.differs = true;                                       // it may be found
        uint64_t entry = 0;
        if (what == READ || what == READ_LIST) {
            s.power->bad_reads = what == READ ? 1 : 1000;       // a block of the list may be asked for ahead, and then once more
            auto st = s.shard->room(what == READ ? f.actor : large[0]);
            for (size_t i = 1; st && i < large.size(); i++) st = s.shard->room(large[i]);      // some were loaded to hear of the open
            s.power->bad_reads = 0;
            REQUIRE_FALSE(st);
            CHECK(error_code(st.error()) == ErrorCode::REFUSED);
            CHECK_THAT(message_of(st), ContainsSubstring("a bad sector"));
            f.ticks(1);
        }
        else if (what >= SEND) {
            if (what == SEND_MEANWHILE) {
                s.shard->forward(actor_of(6, MARKS), note(0, 5));
                s.asked = ++w.marks;
                must(s.shard->turn(++w.play.now));
                s.entry = s.shard->tried();
                REQUIRE(s.shard->under_way());
            }
            const std::string why = what == SEND ? message_of(s.shard->send(f.actor, note(0, 5))) : message_of(s.shard->room(f.actor));
            CHECK_THAT(why, ContainsSubstring("cannot be read on this server") && ContainsSubstring("queue of the actor"));
            w.tick(s);
        }
        else {
            REQUIRE(must(s.shard->room(f.actor)) > 0);          // its row and its queue were read
            s.machine->load = [&s](uint64_t) -> Expected<void> { s.power->bad_reads = 1; return {}; };
            if (what == LOOK) {
                const auto st = s.shard->look(f.actor, [](Body&) {});
                CHECK(error_code(st.error()) == ErrorCode::REFUSED);
                CHECK_THAT(message_of(st), ContainsSubstring("a bad sector"));
                CHECK(s.shard->leads());
                f.ticks(1);
            }
            else {
                must(s.shard->send(f.actor, note(0, 5)));
                s.asked = ++w.marks;
                must(s.shard->turn(++w.play.now));
                entry = s.entry = s.shard->tried();
                REQUIRE(s.shard->under_way());
                f.deliver();
                CHECK(s.shard->fate() == Shard::Fate::THERE);
            }
            CHECK_THAT(s.shard->useless(), ContainsSubstring("a bad sector"));
        }
        CHECK_FALSE(s.shard->useless().empty());
        CHECK_FALSE(s.shard->leads());
        CHECK_FALSE(s.shard->under_way());
        const uint64_t operations = s.power->operations;
        must(s.shard->keep());                                  // what it did of the turn stays nowhere
        CHECK(s.power->operations == operations);
        f.deliver();
        CHECK(w.lost == lost + 1);
        CHECK(s.shard->broken().empty());
        CHECK(s.shard->leader() != s.id);
        CHECK_THAT(message_of(s.shard->turn(w.play.now)), ContainsSubstring("does not lead"));
        CHECK(s.power->bad_reads == 0);
        s.machine->load = {};
        f.l = &elect(w, &s);
        CHECK(f.l->shard->done() >= entry);
        CHECK(f.l->shard->stuck().empty());
        f.ticks(12);
        CHECK(w.replaced == 1);
        f.lead();
        f.same();
        CHECK(w.useless == 1);
    }
}

// There is nobody else who could read it.
TEST_CASE("a shard of one server that can't read something", "[shard][copies]")
{
    for (const auto& [state, learner]: std::vector<std::pair<bool, bool>>{{true, false}, {false, false}, {true, true}, {false, true}})
    {
        INFO("state " << state << ", learner " << learner);
        Power power;
        Teller::Machine machine;
        const std::vector<uint64_t> friends{actor_of(0, 100)};
        const auto maker = [&](std::string_view type, uint64_t actor) -> Expected<std::unique_ptr<Body>> { return std::make_unique<Teller>(friends, actor, type, &machine); };
        Shard::Settings set;
        set.cache_mb = 8;
        set.loaded = 0;
        set.point_bytes = 1;
        if (learner) set.others = Shard::Others{.self = 1, .servers = {1}, .send = [](replication::Message) {}};
        auto shard = must(open(power, true, set, maker));
        if (learner) must(shard->change(replication::Change::ADD_LEARNER, 2));          // it has no vote, and may have no state
        const uint64_t actor = must(shard->make("t@1"));
        must(shard->send(actor, note(0, 5)));
        must(shard->turn(1));
        for (int i = 0; i < 3; i++) {
            shard->forward(actor_of(6, MARKS), note(0, 5));
            must(shard->turn(2 + i));
        }
        shard.reset();
        if (state) for (int i = 0; i < 40; i++) write_row(std::make_unique<Wired>(power, 0), 3, 1'000'000 + i, 0, std::vector<uint8_t>(2'000));
        else write_row(std::make_unique<Wired>(power, 0), 2, number_of(actor), 1'000'000, std::vector<uint8_t>{0xff});
        shard = must(open(power, false, set, maker));
        CHECK(shard->leads());
        CHECK(shard->learners().size() == size_t(learner));
        if (state) {
            // The actor stops, and the others go on.
            machine.load = [&](uint64_t) -> Expected<void> { power.bad_reads = 1; return {}; };
            must(shard->send(actor, note(0, 5)));
            must(shard->turn(10));
            CHECK(power.bad_reads == 0);
            const auto stuck = shard->stuck();
            REQUIRE(stuck.size() == 1);
            CHECK(stuck[0].first == actor);
        }
        else {
            const auto st = shard->send(actor, note(0, 5));
            CHECK(error_code(st.error()) == ErrorCode::CORRUPT_DATA);
            CHECK_THAT(message_of(st), ContainsSubstring("queue of the actor"));
        }
        machine.load = {};
        CHECK(shard->useless().empty());
        CHECK(shard->leads());
        shard->forward(actor_of(6, MARKS), note(0, 5));
        must(shard->turn(11));
        CHECK(shard->broken().empty());
    }
}

// Whatever a turn and its commit read may be a bad sector. That is an error and no exception, and the turn is there once or not at all.
TEST_CASE("a turn in which any block can't be read", "[shard][copies]")
{
    constexpr uint64_t MANY = 3000;                             // rows in several blocks
    const std::vector<uint64_t> friends{actor_of(0, 100)};
    const auto maker = [&](std::string_view type, uint64_t actor) -> Expected<std::unique_ptr<Body>> { return std::make_unique<Teller>(friends, actor, type); };
    Shard::Settings set;
    set.cache_mb = 8;
    set.point_bytes = 1;
    Power base;
    std::vector<uint64_t> all;
    {
        auto shard = must(open(base, true, set, maker));
        for (uint64_t i = 0; i < MANY; i++) {
            all.push_back(must(shard->make("t@1")));
            must(shard->send(all.back(), note(0, 5)));
        }
        while (must(shard->turn(1))) {}
        must(shard->keep());
    }
    const auto is_there = [](Shard& s) {
        size_t n = 0;
        for (const auto& [number, t]: seen(s, 0, 0).out) n += t.contains(std::format(" to {} ", actor_of(6, MARKS)));
        return n;
    };
    size_t failed = 0, reads = 0;
    for (bool over = false; !over; reads++)
    {
        INFO("read " << reads);
        REQUIRE(reads < 1000);
        Power power(base);
        auto shard = must(open(power, false, set, maker));
        power.good_reads = int(reads);
        power.bad_reads = 1;
        auto made = shard->make("t@1");
        shard->forward(actor_of(6, MARKS), note(0, 5));
        for (const uint64_t i: {MANY / 6, MANY / 2}) if (made) made = shard->send(all[i], note(0, 5)).transform([] { return uint64_t{0}; });
        const auto did = made ? shard->turn(2) : Expected<size_t>(std::unexpected(std::move(made.error())));
        over = std::exchange(power.bad_reads, 0) == 1;
        if (!did) {
            failed++;
            CHECK_THAT(to_string(did.error()), ContainsSubstring("a bad sector"));
        }
        CHECK((did.has_value() || !over));
        shard.reset();
        shard = must(open(power, false, set, maker));
        const size_t there = is_there(*shard);
        CHECK(there <= 1);
        if (did) CHECK(there == 1);
        must(shard->make("t@1"));
        shard->forward(actor_of(6, MARKS), note(0, 5));
        must(shard->turn(3));
        CHECK(is_there(*shard) == there + 1);
    }
    CHECK(failed > 1);
    CHECK(reads > 5);
}

// Without a log the shard reads itself again after a turn that failed. If that fails too it does nothing till it is opened again: it was read in
// part, had no work any more, and gave the numbers of its actors a second time.
TEST_CASE("a turn of a shard without a log in which any block can't be read", "[shard]")
{
    constexpr uint64_t MANY = 3000;
    const std::vector<uint64_t> friends{actor_of(0, 100)};
    const auto maker = [&](std::string_view type, uint64_t actor) -> Expected<std::unique_ptr<Body>> { return std::make_unique<Teller>(friends, actor, type); };
    Shard::Settings set;
    set.cache_mb = 8;
    // Of a cache so small that what the shard reads again is read from the disk.
    const auto open_it = [&](Power& p, bool fresh) {
        if (!fresh) ::setenv("MEMORIA_SWMR_CACHE_BOUND", "65536", 1);
        auto shard = Shard::open(std::make_unique<Wired>(p, 0), fresh, set, maker);
        ::unsetenv("MEMORIA_SWMR_CACHE_BOUND");
        return must(std::move(shard));
    };
    Power base;
    std::vector<uint64_t> all;
    {
        auto shard = open_it(base, true);
        for (uint64_t i = 0; i < MANY; i++) {
            all.push_back(must(shard->make("t@1")));
            must(shard->send(all.back(), note(0, 5)));
        }
        while (must(shard->turn(1))) {}
        must(shard->keep());
    }
    const auto marks = [](Shard& s) {
        size_t n = 0;
        for (const auto& [number, t]: seen(s, 0, 0).out) n += t.contains(std::format(" to {} ", actor_of(6, MARKS)));
        return n;
    };
    size_t failed = 0, broke = 0, stopped = 0;
    for (const int bad: {1, 2, 1000})
    {
        size_t reads = 0;
        for (bool over = false; !over; reads++)
        {
            INFO("read " << reads << ", and so many fail: " << bad);
            REQUIRE(reads < 1000);
            Power power(base);
            auto shard = open_it(power, false);
            power.good_reads = int(reads);
            power.bad_reads = bad;
            uint64_t last = all.back();
            const std::vector<uint64_t> two{all[MANY / 6], all[MANY / 2]};
            const auto round = [&](int64_t now) {
                const auto made = shard->make("t@1");
                bool taken = made.has_value();
                shard->forward(actor_of(6, MARKS), note(0, 5));
                for (const uint64_t a: two) taken = shard->send(a, note(0, 5)).has_value() && taken;
                const auto did = shard->turn(now);
                if (made && did) last = std::max(last, *made);
                return std::pair(taken, did.has_value());
            };
            const auto [taken, did] = round(2);
            over = std::exchange(power.bad_reads, 0) == bad;
            failed += !did;
            CHECK(((taken && did) || !over));
            if (!shard->broken().empty()) {
                broke++;
                REQUIRE_FALSE(did);
                CHECK_FALSE(shard->make("t@1"));
                CHECK_FALSE(shard->turn(3));
                CHECK_FALSE(shard->look(all[0], [](Body&) {}));
                shard = open_it(power, false);
            }
            if (!did) {                         // nothing of it has been, but what a later turn took with it
                CHECK(marks(*shard) == 0);
                CHECK(round(3) == std::pair(true, true));
            }
            stopped += shard->stuck().size();
            for (int64_t now = 4; shard->busy() || shard->wake(); now++) {
                REQUIRE(now < 1000);
                must(shard->turn(std::max(now, shard->wake().value_or(0))));
            }
            CHECK(shard->stuck().empty());
            CHECK(marks(*shard) == 1);
            CHECK(must(shard->make("t@1")) > last);
            must(shard->turn(100'000));
        }
        CHECK(reads > 5);
    }
    CHECK(failed > 1);
    CHECK(broke > 0);
    CHECK(stopped > 0);
}

// The log's end that others may ask for has a limit in bytes too.
TEST_CASE("what a shard's log keeps for others in bytes", "[shard][copies]")
{
    for (const bool little: {false, true}) {
        INFO("little " << little);
        Lacking f([&](Shard::Others& o) { if (little) o.keep_bytes = 1; }, 0, [](Lacking& x) {
            for (int i = 0; i < 30; i++) {
                x.turn([&](Shard& s) {
                    auto bytes = note(0, 5);
                    bytes.resize(20'000);
                    must(s.send(x.actor, bytes));
                });
            }
        });
        f.ticks(20);
        CHECK(f.w.lacked == little);
        f.same();
    }
}

// How much a turn takes is said by the server that leads, also after it did the turns of another one.
TEST_CASE("a turn has the settings of the server that leads", "[shard][copies]")
{
    World w(1, 3);
    w.settings = [](uint64_t id, Shard::Settings& s) { s.turn = id * 2; s.loaded = 100; };
    for (Server& s: w.servers) w.crash(s);
    w.net.clear();
    const auto quiet = [&] { while (!w.net.empty()) w.deliver(0); };
    uint64_t actor = 0;
    const Server* before = nullptr;
    std::set<uint64_t> led;
    for (int n = 0; n < 12 && led.size() < 3; n++)
    {
        Server& l = elect(w, before);
        led.insert(l.id);
        if (!actor) {
            actor = must(l.shard->make("t@1"));
            w.play.friends = {actor};
        }
        for (int i = 0; i < 20; i++) must(l.shard->send(actor, note(0, 5)));
        uint64_t most = 0;                                      // of a turn; those that are had once more count too, so some turns have fewer new ones
        while (l.shard->busy()) {
            // Without what an actor whose state is read has once more.
            const auto new_ones = [&] { return l.shard->stats().taken - l.shard->stats().again; };
            const uint64_t had = new_ones();
            l.asked = ++w.marks;
            must(l.shard->turn(++w.play.now));
            quiet();
            REQUIRE_FALSE(l.shard->under_way());
            const uint64_t took = new_ones() - had;
            CHECK(took <= l.id * 2);
            most = std::max(most, took);
        }
        CHECK(most == l.id * 2);
        // The others go on without it.
        part(w, &l);
        before = &l;
        (void)elect(w, before);
        part(w, nullptr);
        for (int i = 0; i < 3; i++) for (Server& s: w.servers) { w.tick(s); quiet(); }
    }
    CHECK(led.size() == 3);
}

// Whoever gave it that was not told that it is there. When the server leads again, that is not in its first turn.
TEST_CASE("a shard is handed over to another server", "[shard][copies]")
{
    Few f;
    World& w = f.w;
    Shard& l = *f.l->shard;
    Shard& o = *f.other->shard;
    const uint64_t to = f.other->id;
    f.send(1, 5);
    f.ticks(3);
    CHECK((l.voters() == std::vector<uint64_t>{1, 2, 3}));
    CHECK((o.voters() == std::vector<uint64_t>{1, 2, 3}));
    CHECK(l.lacks(to, true) == 0);
    CHECK_FALSE(l.lacks(f.l->id, true));
    CHECK_FALSE(o.lacks(f.l->id, true));
    CHECK(l.hands_to() == 0);
    CHECK_THAT(message_of(o.hand_over(f.l->id)), ContainsSubstring("does not lead"));
    CHECK_THAT(message_of(l.hand_over(7)), ContainsSubstring("is no voter that could lead"));
    CHECK(l.broken().empty());

    // Not while a turn is under way.
    must(l.send(f.actor, note(0, 5)));
    f.l->asked = ++w.marks;
    must(l.turn(++w.play.now));
    f.l->entry = l.tried();
    REQUIRE(l.under_way());
    CHECK_THAT(message_of(l.hand_over(to)), ContainsSubstring("is not confirmed yet"));
    f.deliver();
    REQUIRE_FALSE(l.under_way());

    // It hears nothing, and the leader goes on with what it was given before.
    must(l.send(f.actor, note(0, 5)));
    const uint64_t before = l.stats().taken;
    part(w, f.other);
    must(l.hand_over(to));
    CHECK(l.hands_to() == to);
    CHECK_THAT(message_of(l.send(f.actor, note(0, 5))), ContainsSubstring("is to lead the shard"));
    CHECK_THAT(message_of(l.make("t@1")), ContainsSubstring("is to lead the shard"));
    CHECK_THAT(message_of(l.turn(++w.play.now)), ContainsSubstring("is to lead the shard"));
    CHECK_THAT(message_of(l.hand_over(to)), ContainsSubstring("is to lead the shard"));
    f.ticks(9);
    CHECK(l.hands_to() == to);
    f.ticks(1);
    CHECK(l.hands_to() == 0);
    CHECK(l.leads());
    CHECK(l.busy());
    part(w, nullptr);
    f.turn([](Shard&) {});
    CHECK(l.stats().taken == before + 1);
    f.ticks(3);

    // It leads at once, and has the last turn.
    const uint64_t done = l.done();
    must(l.send(f.actor, note(0, 5)));                          // of no turn: gone
    must(l.hand_over(to));
    f.deliver();
    REQUIRE(o.leads());
    CHECK_FALSE(l.leads());
    CHECK(l.hands_to() == 0);
    CHECK(o.done() >= done);
    f.l = f.other;
    f.same();
}

// The next leader, whose clock may be behind, goes on from there like the others.
TEST_CASE("the last turn before another server leads changes nothing", "[shard][copies]")
{
    Few f;
    World& w = f.w;
    f.send(1, 5);
    f.turn([](Shard& s) { s.follow("q@1"); });
    for (int k = 0; k < 4; k++) {
        INFO("lead " << k);
        for (int i = 0; i < 3; i++) f.turn([](Shard& s) { s.follow("q@1"); });         // the first ones have something of the open to do
        w.play.now += 100;
        f.turn([](Shard& s) { s.follow("q@1"); });
        f.turn([](Shard& s) { s.follow("q@1"); });              // the others do the one before it
        f.ticks(2);
        if (k >= 2) for (Server& s: w.servers) if (&s != f.l) must(s.shard->keep());      // the others may have the time in their stores
        Server& next = w.servers[f.l->id % 3];
        must(f.l->shard->hand_over(next.id));
        f.deliver();
        REQUIRE(next.shard->leads());
        f.l = &next;
        w.play.now -= 90;
        if (k % 2) f.turn([](Shard& s) { s.follow("q@1"); });
        for (int i = 0; i < 3; i++) f.send(1, 5);
        f.ticks(2);
        for (Server& s: w.servers) {
            CHECK(s.shard->useless() == "");
            w.look(s);
        }
    }
    f.same();
}

TEST_CASE("a shard of one server is not handed over", "[shard][copies]")
{
    const auto dir = std::filesystem::temp_directory_path() / std::format("memoria-actors-copies-{}", ::getpid());
    std::filesystem::remove_all(dir);
    Shard::Settings set;
    set.cache_mb = 8;
    const auto s = must(Shard::open(dir.string(), set, [](std::string_view, uint64_t) -> Expected<std::unique_ptr<Body>> { return make_error(ErrorCode::INVALID_ARGUMENT, "no types"); }));
    CHECK_THAT(message_of(s->hand_over(2)), ContainsSubstring("has no log"));
    CHECK(s->broken().empty());
    CHECK(s->hands_to() == 0);
    CHECK_FALSE(s->lacks(2, false));
    CHECK(s->voters().empty());
    std::filesystem::remove_all(dir);
}

TEST_CASE("what a leader was given before it was deposed is gone", "[shard][copies]")
{
    World w(2, 3);
    w.refuses = [](const Entry&) { return false; };
    uint64_t actor = 0;
    Server& l = elect(w, nullptr);
    w.give(l, {[&](Shard& s) { return std::to_string(actor = w.play.friends[0] = must(s.make("t@1"))); }});
    while (l.given) w.give(l, {});
    while (!w.net.empty()) w.deliver(0);
    REQUIRE_FALSE(l.shard->under_way());
    w.heal();

    must(l.shard->send(actor, note(0, 5)));
    l.shard->forward(OURS, {});
    must(l.shard->unmake(actor));                               // and no turn
    l.given = true;
    part(w, &l);
    Server& second = elect(w, &l);
    // The next one does that too, and it can't be done twice.
    w.give(second, {[&](Shard& s) { return message_of(s.unmake(actor)); }});
    while (second.given) w.give(second, {});
    while (!w.net.empty()) w.deliver(0);
    REQUIRE_FALSE(second.shard->under_way());
    w.parted.clear();
    for (int i = 0; i < 30 && l.shard->leads(); i++) { for (Server& s: w.servers) w.tick(s); while (!w.net.empty()) w.deliver(0); }
    REQUIRE_FALSE(l.shard->leads());
    // It leads again when the other two are without each other for a while.
    for (int n = 0; n < 20 && !l.shard->leads(); n++) {
        const Server& now = elect(w, nullptr);
        if (&now == &l) break;
        part(w, &now);
        (void)elect(w, &now);
        part(w, nullptr);
    }
    REQUIRE(l.shard->leads());
    CHECK(second.id != l.id);
    w.heal();
    for (Server& s: w.servers) {
        CHECK(s.shard->broken().empty());
        CHECK(ours_in(*s.shard) == 0);
        CHECK(s.shard->types().empty());
    }
}

// A new leader has run the last turn, and waits for what it refused to be confirmed. It is deposed then, and the next one refuses nothing.
TEST_CASE("a new leader that is deposed before it leads", "[shard][copies]")
{
    World w(3, 3);
    bool slow = false;
    w.refuses = [&](const Entry& e) { return slow && e.time == w.play.now; };     // of the last turn
    uint64_t actor = 0;
    Server& first = elect(w, nullptr);
    w.give(first, {[&](Shard& s) { return std::to_string(actor = w.play.friends[0] = must(s.make("t@1"))); }});
    while (first.given) w.give(first, {});
    while (!w.net.empty()) w.deliver(0);
    w.heal();
    Server& l = *w.leader();

    // The others have its turn, and it does not hear that.
    REQUIRE_FALSE(l.shard->under_way());
    must(l.shard->send(actor, note(0, 5)));
    l.shard->forward(OURS, {});
    must(l.shard->turn(++w.play.now));
    for (const Server& o: w.servers) if (o.id != l.id) w.parted.emplace(o.id, l.id);
    while (!w.net.empty()) w.deliver(0);
    REQUIRE(l.shard->under_way());
    part(w, &l);
    slow = true;
    Server* second = nullptr;
    for (int n = 0; n < 1000 && !second; n++) {
        for (Server& s: w.servers) if (s.id != l.id) w.tick(s);
        while (!w.net.empty() && !second) {
            w.deliver(0);
            for (Server& s: w.servers) if (s.id != l.id && s.shard->under_way()) second = &s;
        }
    }
    REQUIRE(second);
    CHECK_FALSE(second->shard->leads());
    slow = false;
    w.net.clear();
    part(w, second);
    Server& third = elect(w, second);
    CHECK(third.shard->leads());
    w.heal();
    for (Server& s: w.servers) {
        CHECK_FALSE(s.shard->under_way());
        CHECK(ours_in(*s.shard) == 1);
        CHECK(seen(*s.shard, 0, 0).bad.empty());
    }
}

TEST_CASE("a shard gets other servers", "[shard][copies]")
{
    using enum replication::Change;
    Few f;
    World& w = f.w;
    f.send(1, 5);
    f.ticks(3);
    Shard& l = *f.l->shard;
    Server& n = w.comes();
    CHECK(n.shard->useless() == Shard::NEW);
    CHECK(n.shard->voters().empty());
    CHECK_FALSE(n.shard->out());
    CHECK_FALSE(n.shard->leads());
    CHECK(l.changed());
    CHECK_THAT(message_of(f.other->shard->change(ADD_LEARNER, 4)), ContainsSubstring("does not lead"));
    CHECK_THAT(message_of(l.change(ADD_LEARNER, 1)), ContainsSubstring("is a member already"));
    CHECK_THAT(message_of(l.change(REMOVE, f.l->id)), ContainsSubstring("is to hand it over before"));
    CHECK(l.broken().empty());

    // Not while a turn is under way. Turns go on while a change is.
    must(l.send(f.actor, note(0, 5)));
    f.l->asked = ++w.marks;
    must(l.turn(++w.play.now));
    f.l->entry = l.tried();
    CHECK_THAT(message_of(l.change(ADD_LEARNER, 4)), ContainsSubstring("a turn of the shard 0 is not confirmed yet"));
    f.deliver();
    must(l.change(ADD_LEARNER, 4));
    CHECK_FALSE(l.changed());
    CHECK((l.learners() == std::vector<uint64_t>{4}));
    f.send(0, 5);
    CHECK(l.changed());

    f.ticks(15);
    CHECK(w.replaced == 1);
    CHECK(n.shard->useless().empty());
    CHECK((n.shard->learners() == std::vector<uint64_t>{4}));
    CHECK_FALSE(n.shard->out());
    CHECK_FALSE(l.lacks(4, false));                             // it has no vote
    must(l.change(MAKE_VOTER, 4));
    f.send(0, 5);
    f.ticks(2);
    CHECK(l.lacks(4, true) == 0);
    CHECK(l.voters().size() == 4);
    f.same();

    // It is opened again, and knows them.
    w.crash(n);
    CHECK(n.shard->useless().empty());
    CHECK(n.shard->voters().size() == 4);
    f.ticks(3);

    // It leads, and the others go.
    must(l.hand_over(4));
    f.deliver();
    REQUIRE(n.shard->leads());
    Server& was = *f.l;
    f.l = &n;
    f.send(1, 5);
    must(n.shard->change(REMOVE, was.id));
    f.deliver();
    f.send(0, 5);
    CHECK(was.shard->out());
    CHECK(was.shard->leader() != was.id);
    CHECK(n.shard->voters().size() == 3);
    f.ticks(30);
    CHECK(was.shard->leader() == 0);
    CHECK(n.shard->leads());
    w.crash(was);
    CHECK(was.shard->out());
    for (Server& s: w.servers) {
        if (!w.is_in(s) || s.id == 4) continue;
        must(n.shard->change(REMOVE, s.id));
        f.deliver();
        f.ticks(2);
    }
    CHECK((n.shard->voters() == std::vector<uint64_t>{4}));
    for (int i = 0; i < 3; i++) f.send(1, 5);
    // Alone it leads when it is opened.
    w.crash(n);
    CHECK(n.shard->leads());
    f.send(1, 5);
    const Seen now = seen(*n.shard, 0, 0);
    CHECK(now.out.size() > 5);
}

// The power goes while a server comes or goes: at each write.
TEST_CASE("a power cut in a change of the servers", "[shard][copies]")
{
    using enum replication::Change;
    size_t cut = 0;
    for (uint64_t at = 1; at < 40; at++)
    {
        INFO("operation " << at);
        Few f;
        World& w = f.w;
        w.comes();
        f.send(1, 5);
        f.ticks(3);
        Server& s = *f.l;
        s.power->cut_at = s.power->operations + at;
        const auto st = s.shard->change(ADD_LEARNER, 4);
        s.power->cut_at = s.power->cut() ? s.power->cut_at : 0;
        if (!st) {
            cut++;
            CHECK_FALSE(s.shard->broken().empty());
            CHECK_THAT(message_of(s.shard->change(ADD_LEARNER, 4)), ContainsSubstring("has to be opened again"));
            w.crash(s);
        }
        f.lead();
        f.deliver();
        f.ticks(3);
        // It is there, or can be made.
        if (!f.l->shard->changed() || f.l->shard->learners().empty()) must(f.l->shard->change(ADD_LEARNER, 4));
        f.ticks(20);
        CHECK(w.servers[3].shard->useless().empty());
        f.send(1, 5);
        if (st) break;
    }
    CHECK(cut > 1);
}

// Its log says that nobody else has a vote, and that it lost its end. Whoever had a vote before may know of more.
TEST_CASE("the only server of a shard lost the end of its log", "[shard][copies]")
{
    if (std::getenv("MEMORIA_SWMR_SINGLE_FLUSH")) SKIP("the environment says how many flushes there are");
    using enum replication::Change;
    Few f([](uint64_t, Shard::Settings& s) { s.point_bytes = 16 * MB; s.point_time = std::chrono::hours(1); });
    World& w = f.w;
    f.send(3, 5);
    for (int i = 0; i < 3; i++) f.send(0, 5);
    Server& s = *f.l;
    for (Server& o: w.servers) {
        if (&o == &s) continue;
        must(s.shard->change(REMOVE, o.id));
        f.ticks(2);
    }
    REQUIRE(s.shard->changed());
    REQUIRE(s.shard->voters().size() == 1);
    w.comes();
    must(s.shard->change(ADD_LEARNER, 4));
    s.power->cut_at = s.power->operations + 1;                  // it is not closed
    s.shard.reset();
    s.power->back([] { return false; });
    test::DiskDevice device(*s.power->disks[1]);
    memoria::tests::LastPoint point(device);
    REQUIRE(point.kind == memoria::tests::LastPoint::Kind::UNFLUSHED);
    REQUIRE(point.size() > 0);
    point.damage_all();
    w.net.clear();
    // Nobody could give it another state, not the learner either. With a program that does something else it is an error, and nothing is written down.
    w.wrong = s.id;
    std::string why;
    const auto heard = [&](const auto& went) {
        if (!went && why.empty()) why = message_of(went);
        if (went) CHECK_FALSE(went->replaced);
    };
    must(w.start(s, false));
    CHECK_FALSE(s.shard->loss().empty());
    for (int n = 0; why.empty() && n < 100; n++) {
        for (Server& o: w.servers) {
            if (&o == &s) heard(s.shard->tick());
            else w.tick(o);
        }
        while (!w.net.empty() && why.empty()) {
            if (w.net.front().to != s.id) {
                w.deliver(0);
                continue;
            }
            const auto m = w.net.front();
            w.net.erase(w.net.begin());
            heard(s.shard->hear(m));
        }
        CHECK(s.shard->useless().empty());
    }
    w.net.clear();
    CHECK_THAT(why, ContainsSubstring("made something else here"));
    s.shard.reset();
    w.wrong = 0;
    // The same if a row is damaged.
    {
        auto damaged = std::make_unique<Power>(*s.power);
        write_record(std::make_unique<Wired>(*damaged, 0), bad_row(f.actor));
        std::swap(s.power, damaged);
        for (int i = 0; i < 2; i++) CHECK(error_code(w.start(s, false).error()) == ErrorCode::CORRUPT_DATA);
        std::swap(s.power, damaged);
    }
    must(w.start(s, false));
    CHECK(s.shard->voters().size() == 1);
    CHECK_FALSE(s.shard->leads());
    CHECK_THAT(message_of(s.shard->turn(1)), ContainsSubstring("does not lead"));
    f.lead();
    CHECK(f.l == &s);
    for (int i = 0; i < 3; i++) f.send(1, 5);
    // It has all now, and needs nobody.
    w.crash(s);
    CHECK(s.shard->leads());
    f.send(1, 5);
}
