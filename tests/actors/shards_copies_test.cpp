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

// Directories of shards on several servers (docs/shard-copies-design.md, SC-b and SC-c), in one process: the way between them is the test's.

#include <memoria/actors/shards.hpp>

#include <memoria/core/error_adapters.hpp>
#include <memoria/store/device/shared_device.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "shard_world.hpp"

#include "full_disk.hpp"

#include "../../dsl-engine/actors/lib/notes.hpp"

#include <array>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <mutex>
#include <set>
#include <thread>

using Catch::Matchers::ContainsSubstring;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

// Messages go at once, in the sender's thread, if they are not lost.
class Net {
public:
    explicit Net(uint64_t seed): dice_(seed) {}

    std::shared_ptr<Links> of(uint64_t server) { return std::make_shared<End>(*this, server); }

    static constexpr uint64_t ALL = ~uint64_t{};
    void part(uint64_t one, bool on, uint64_t shard = ALL)
    {
        const std::lock_guard guard(lock_);
        if (on) parted_.emplace(one, shard);
        else parted_.erase({one, shard});
    }
    std::atomic<uint64_t> deaf{};           // nothing comes to this server, but what it sends does
    std::atomic<unsigned> bad{};            // in a hundred: lost, and as many come twice
    std::atomic<size_t> sent{}, lost{}, notes{};
    // Of notes only: those from one server to another are lost.
    void mute(uint64_t from, uint64_t to, bool on)
    {
        const std::lock_guard guard(lock_);
        if (on) mute_.emplace(from, to);
        else mute_.erase({from, to});
    }
    // Sees all that is sent, a message or a note, and says what is lost of it.
    using Gate = std::function<bool(uint64_t from, uint64_t to, const replication::Message*, const actors::Bytes*)>;
    void gate(Gate g)
    {
        const std::lock_guard guard(lock_);
        gate_ = std::move(g);
    }
    // The same for the messages of one shard.
    void tap(uint64_t shard, std::function<bool(const replication::Message&)> t)
    {
        const std::lock_guard guard(lock_);
        tapped_ = shard;
        tap_ = std::move(t);
    }
    // What the test says as the server `from`. It comes always.
    void say(uint64_t from, uint64_t to, uint64_t shard, const actors::Bytes& note)
    {
        if (const auto t = there(to)) {
            const std::lock_guard guard(t->lock);
            if (t->take) t->hear(from, shard, note);
        }
    }
    void say(uint64_t shard, const replication::Message& m)
    {
        if (const auto t = there(m.to)) {
            const std::lock_guard guard(t->lock);
            if (t->take) t->take(shard, m);
        }
    }

private:
    struct End final: Links {
        Net& net;
        const uint64_t self;
        End(Net& n, uint64_t s): net(n), self(s) {}
        Expected<void> start(Take take, Hear hear) override
        {
            const std::lock_guard guard(net.lock_);
            net.ends_[self] = std::make_shared<Taker>(std::move(take), std::move(hear));
            return {};
        }
        void send(uint64_t shard, replication::Message m) override
        {
            const uint64_t to = m.to;
            net.send(self, to, shard, [&](Taker& t) { t.take(shard, m); }, &m, nullptr);
        }
        void tell(uint64_t to, uint64_t shard, actors::Bytes note) override
        {
            net.notes++;
            net.send(self, to, shard, [&](Taker& t) { t.hear(self, shard, note); }, nullptr, &note);
        }
        void stop() noexcept override
        {
            std::shared_ptr<Taker> mine;
            {
                const std::lock_guard guard(net.lock_);
                mine = std::exchange(net.ends_[self], nullptr);
            }
            if (mine) {
                const std::lock_guard guard(mine->lock);        // nobody is in it when this returns
                mine->take = {};
            }
        }
    };
    struct Taker {
        std::mutex lock;
        Links::Take take;
        Links::Hear hear;
        Taker(Links::Take t, Links::Hear h): take(std::move(t)), hear(std::move(h)) {}
    };

    std::shared_ptr<Taker> there(uint64_t server)
    {
        const std::lock_guard guard(lock_);
        const auto it = ends_.find(server);
        return it == ends_.end() ? nullptr : it->second;
    }

    void send(uint64_t from, uint64_t whom, uint64_t shard, auto&& give, const replication::Message* m, const actors::Bytes* note)
    {
        std::shared_ptr<Taker> to;
        int times = 1;
        {
            const std::lock_guard guard(lock_);
            sent++;
            if (const auto it = ends_.find(whom); it != ends_.end()) to = it->second;
            const unsigned n = unsigned(dice_() % 100);
            const auto parted = [&](uint64_t one) { return parted_.contains({one, ALL}) || parted_.contains({one, shard}); };
            if (gate_ && !gate_(from, whom, m, note)) times = 0;
            else if (tap_ && m && shard == tapped_ && !tap_(*m)) times = 0;
            else if (parted(from) || parted(whom) || whom == deaf || n < bad || (note && mute_.contains({from, whom}))) times = 0;
            else if (n < 2 * bad) times = 2;
            lost += times == 0;
        }
        if (!to) return;
        for (; times; times--) {
            const std::lock_guard guard(to->lock);
            if (to->take) give(*to);
        }
    }

    std::mutex lock_;
    std::mt19937_64 dice_;
    std::map<uint64_t, std::shared_ptr<Taker>> ends_;
    std::set<std::pair<uint64_t, uint64_t>> parted_;       // a server, for a shard
    std::set<std::pair<uint64_t, uint64_t>> mute_;
    Gate gate_;
    uint64_t tapped_{};
    std::function<bool(const replication::Message&)> tap_;
};

// Before a gate or a tap that knows of the test's variables: a check that fails ends the test, and the network goes on for a while.
struct Untapped {
    Net& net;
    explicit Untapped(Net& n): net(n) {}
    ~Untapped()
    {
        net.gate({});
        net.tap(0, {});
    }
};

// Sends all that it gets to the outside, or to another one first.
struct Echo final: Body {
    bool other;                             // a program that is another one
    std::atomic<int>& fails;                // so many of the next writes on this server
    uint64_t n{};
    Echo(bool o, std::atomic<int>& f): other(o), fails(f) {}
    Expected<bool> open(circuit::Shelf& shelf) override
    {
        bool there = false;
        LOGOS_TRY_VOID(shelf.each(0, 1, [&](int64_t, std::span<const uint8_t> v) -> Expected<bool> {
            n = PackReader(v).number();
            return there = true;
        }));
        return there;
    }
    Expected<void> take(const Entry& e, std::vector<Message>& out) override
    {
        n++;
        PackReader r(e.bytes);
        const uint64_t attempt = r.number(), then = r.number();
        PackWriter w;
        w.number(attempt);
        w.number(then ? 0 : n + other);
        out.push_back({then ? then : OUTSIDE, std::move(w.out)});
        return {};
    }
    // How many it took.
    Expected<actors::Bytes> answer(std::span<const uint8_t> question) override
    {
        if (!question.empty()) return make_error(ErrorCode::PARSE_ERROR, "what is \"{}\"?", std::string(question.begin(), question.end()));
        PackWriter w;
        w.number(n);
        return std::move(w.out);
    }
    Expected<bool> follow(Body& before, const Entry&, std::vector<Message>&) override
    {
        n = static_cast<Echo&>(before).n;
        return true;
    }
    std::optional<int64_t> wake() const override { return std::nullopt; }
    size_t bytes() const override { return 100; }
    Expected<void> write(circuit::Shelf& shelf) override
    {
        if (fails > 0 && fails-- > 0) return make_error(ErrorCode::IO, "no room for the state");
        PackWriter w;
        w.number(n);
        return shelf.put(0, w.out);
    }
    void done(bool) noexcept override {}
};

// `then`: the actor that has it next.
actors::Bytes number(uint64_t n, uint64_t then = 0)
{
    PackWriter w;
    w.number(n);
    w.number(then);
    return std::move(w.out);
}

// Three servers with a directory each, or as many as a test wants.
struct Cluster {
    static constexpr size_t MOST = 16;
    struct One {
        std::shared_ptr<Shards> shards;
        std::atomic<bool> other{};
        std::atomic<int> fails{};
    };
    fs::path path;
    Net net;
    std::array<One, MOST> servers;
    size_t first{3};
    std::atomic<size_t> n{3};           // `first`: the servers that it is made with, the others join; and all that there ever were
    uint64_t keep{};                    // Others::keep, if it is not 0
    size_t turn_bytes{};                    // Others::turn_bytes, 0: the default
    std::chrono::milliseconds settled{};        // Others::settled: a shard stays where the test wants it
    std::mutex lock;
    // What went out, by the attempt: (shard, number) of the message, and how many the actor had taken. More than one: it was done twice.
    std::map<uint64_t, std::set<std::pair<uint64_t, uint64_t>>> out;
    std::map<std::pair<uint64_t, uint64_t>, std::string> said;
    std::atomic<size_t> again{}, differs{};
    // Of what went out each `keeps`th attempt is not taken there: (number, attempt) by the shard. `over`: the server that was told that one is, `came_back`: it sent it again.
    uint64_t keeps{};
    std::map<uint64_t, std::map<uint64_t, uint64_t>> untaken;
    std::set<std::pair<uint64_t, uint64_t>> tried;      // somebody said that it is taken, and may not know whether that is written
    std::map<std::pair<uint64_t, uint64_t>, uint64_t> over;
    std::array<std::set<std::pair<uint64_t, uint64_t>>, MOST> handed;      // by whom, since it was cleared
    std::atomic<size_t> came_back{}, nonsense{};

    explicit Cluster(std::string_view name, uint64_t seed): path(fs::temp_directory_path() / std::format("memoria-copies-{}-{}", name, ::getpid())), net(seed) { fs::remove_all(path); }
    ~Cluster()
    {
        for (size_t i = 0; i < MOST; i++) close(i);
        fs::remove_all(path);
    }

    Shards::Settings settings(size_t i, size_t shards = 4)
    {
        Shards::Settings s;
        s.shards = shards;
        s.threads = 2;
        s.pin = false;
        s.shard.cache_mb = 8;
        s.shard.point_bytes = 20'000;
        s.others = Shards::Others{.group = "a test", .self = i + 1, .servers = {}, .joins = i >= first, .links = net.of(i + 1), .tick = 10ms, .unknown = 1000ms, .settled = settled};
        for (uint64_t id = 1; id <= first; id++) s.others->servers.push_back(id);
        if (keep) s.others->keep = keep;
        if (turn_bytes) s.others->turn_bytes = turn_bytes;
        return s;
    }
    std::string dir(size_t i) const { return (path / std::format("{}", i + 1)).string(); }
    Expected<void> open(size_t i, std::optional<Shards::Settings> set = {})
    {
        fs::create_directories(path);
        LOGOS_TRY(auto s, Shards::open(dir(i), set ? *set : settings(i), [this, i](std::string_view, uint64_t) -> Expected<std::unique_ptr<Body>> {
            return std::make_unique<Echo>(servers[i].other, servers[i].fails);
        }, [this, i](uint64_t shard, const Shard::Out& o) {
            PackReader r(o.bytes);
            const uint64_t attempt = r.number(), n = r.number();
            const std::lock_guard guard(lock);
            out[attempt].emplace(shard, o.number);
            const std::string all = std::format("{} {} {}", o.from, attempt, n);
            const auto [it, is_new] = said.emplace(std::pair(shard, o.number), all);
            again += !is_new;
            differs += it->second != all;
            handed[i].emplace(shard, o.number);
            if (const auto told = over.find({shard, o.number}); told != over.end()) {
                came_back += told->second == i;
                return true;
            }
            if (!keeps || attempt % keeps) return true;
            untaken[shard].emplace(o.number, attempt);
            return false;
        }));
        const std::lock_guard guard(lock);
        servers[i].shards = std::move(s);
        return {};
    }
    std::shared_ptr<Shards> at(size_t i)
    {
        const std::lock_guard guard(lock);
        return servers[i].shards;
    }
    // The last one that has it closes it.
    void close(size_t i, bool keeps = false)
    {
        std::shared_ptr<Shards> s;
        {
            const std::lock_guard guard(lock);
            s = std::exchange(servers[i].shards, nullptr);
        }
        if (s && keeps) must(s->stop());
        while (s && s.use_count() > 1) std::this_thread::sleep_for(1ms);
    }
    // One in each shard.
    std::vector<uint64_t> actors(size_t shards)
    {
        std::map<uint64_t, uint64_t> all;
        while (all.size() < shards) {
            uint64_t lacks = 0;
            while (all.contains(lacks)) lacks++;
            // Whoever leads that one makes actors in each shard in turn, and is refused those of others.
            const uint64_t a = must(call(lacks, [](Shards& s) { return s.make("echo@1"); }));
            all.emplace(shard_of(a), a);
        }
        std::vector<uint64_t> l;
        for (const auto& [shard, a]: all) l.push_back(a);
        return l;
    }
    // The one that leads the shard, or any.
    std::shared_ptr<Shards> leading(uint64_t shard, size_t any)
    {
        auto s = at(any % n);
        if (const uint64_t l = s ? s->leader(shard) : 0; l && l != any % n + 1) s = at(l - 1);
        return s;
    }
    // Whoever leads the shard and says so of itself, or -1.
    int leads(uint64_t shard)
    {
        for (size_t i = 0; i < n; i++) if (const auto s = at(i); s && s->leader(shard) == i + 1) return int(i);
        return -1;
    }
    // Whoever leads as most of those say that are here, or -1. One that was cut off says that it leads for a while after another one does.
    int agreed(uint64_t shard)
    {
        std::map<uint64_t, size_t> say;
        size_t here = 0;
        for (size_t i = 0; i < n; i++) if (const auto s = at(i)) {
            here++;
            say[s->leader(shard)]++;
        }
        for (const auto& [l, times]: say) if (l && 2 * times > here) return int(l) - 1;
        return -1;
    }
    // All shards are led by this one. `again`: then each is lost and led again, so that it hands on all that is not taken; `handed` has that.
    bool gather(size_t one, size_t shards, bool again = false)
    {
        const auto till = std::chrono::steady_clock::now() + 60s;
        const auto late = [&] { return std::chrono::steady_clock::now() > till; };
        const auto leader = [&](uint64_t shard, int not_this) {
            for (; !late(); std::this_thread::sleep_for(2ms)) if (const int l = agreed(shard); l >= 0 && l != not_this) return l;
            return -1;
        };
        // Nobody else says that it leads.
        const auto alone = [&](uint64_t shard) {
            for (size_t i = 0; i < n; i++) if (const auto s = at(i); s && i != one && s->leader(shard) == i + 1) return false;
            return at(one)->leader(shard) == one + 1;
        };
        const auto back = [&](uint64_t shard) {
            while (!late()) {
                const int l = leader(shard, -1);
                if (l < 0) return false;
                if (l == int(one)) {
                    if (alone(shard)) return true;
                    std::this_thread::sleep_for(2ms);
                    continue;
                }
                net.part(uint64_t(l) + 1, true, shard);
                (void)leader(shard, l);
                net.part(uint64_t(l) + 1, false, shard);
            }
            return false;
        };
        for (uint64_t shard = 0; shard < shards; shard++) if (!back(shard)) return false;
        for (uint64_t shard = 0; again && shard < shards; shard++) {
            net.part(one + 1, true, shard);
            const int l = leader(shard, int(one));
            for (; at(one)->leader(shard) == one + 1; std::this_thread::sleep_for(2ms)) if (late()) return false;
            net.part(one + 1, false, shard);
            {
                const std::lock_guard guard(lock);
                std::erase_if(handed[one], [&](const auto& x) { return x.first == shard; });
            }
            if (l < 0 || !back(shard)) return false;
        }
        return true;
    }
    // A call to whoever leads the shard, or to any server, `first` at first, until it is done or nobody knows. The attempts that were refused go to `refused`.
    template <typename Fn>
    auto call(uint64_t shard, Fn&& fn, std::chrono::seconds most = 30s, std::optional<size_t> first = {}) -> decltype(fn(std::declval<Shards&>()))
    {
        const auto till = std::chrono::steady_clock::now() + most;
        for (size_t i = first.value_or(shard);; i++) {
            if (const auto s = first ? at(i % n) : leading(shard, i)) {
                auto r = fn(*s);
                if (r || error_code(r.error()) != ErrorCode::REFUSED) return r;
                for (uint64_t k = 0; k < n; k++) nonsense += at(k) == s && r.error().message().contains(std::format("is led by the server {}", k + 1));
            }
            if (std::chrono::steady_clock::now() > till) return make_error(ErrorCode::IO, "nobody led the shard {} for {} s", shard, most.count());
            std::this_thread::sleep_for(1ms);
        }
    }
};

}

namespace {

bool in_time_of(std::chrono::milliseconds time, auto&& what)
{
    const auto till = std::chrono::steady_clock::now() + time;
    while (!what()) {
        if (std::chrono::steady_clock::now() > till) return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

// Each call is answered once.
struct Calls {
    std::atomic<uint64_t> asked{}, answered{}, twice{};
    template <typename T, typename Fn>
    std::function<void(Expected<T>)> of(Fn fn)
    {
        asked++;
        return [this, fn = std::move(fn), told = std::make_shared<std::atomic<int>>()](Expected<T> v) {
            if (told->fetch_add(1)) {
                twice++;
                return;
            }
            fn(std::move(v));
            answered++;
        };
    }
    uint64_t open() const { return asked - answered; }
};

}

// SC1, SC2, SC5: whoever was told that it is done finds it, once and in its order, whoever was refused does not, and everybody is told, whatever happens to
// the servers and whichever of them is asked.
TEST_CASE("three directories go on when one is lost (SC1, SC2, SC5)", "[shards][copies]")
{
    const char* const given = std::getenv("MEMORIA_TEST_SEED");
    const uint64_t seed = given ? std::strtoull(given, nullptr, 10) : std::random_device{}();
    INFO("seed " << seed);
    Cluster c("three", seed);
    if (seed % 2) c.keep = 20;                                  // whoever was lost for long gets states
    if (seed % 3 == 0) c.settled = 200ms;
    if (seed / 2 % 2) c.turn_bytes = 1 + seed / 4 % 300;       // a turn has a few calls, and the others wait for the next one
    for (size_t i = 0; i < 3; i++) must(c.open(i));
    const std::vector<uint64_t> actors = c.actors(4);
    {
        const std::lock_guard guard(c.lock);
        c.keeps = 4;
    }
    c.net.bad = 3;
    std::atomic<bool> stops{}, takes{true};
    std::atomic<uint64_t> attempts{}, longest{}, unseen{};
    std::mutex lock;
    std::set<uint64_t> done, refused, unknown, reserved;
    std::vector<std::string> wrong;
    Calls calls;
    // What one client sent through one server to one actor, for that one or for another one; a client that waits: through any server.
    std::map<std::array<uint64_t, 4>, std::vector<uint64_t>> orders;
    const auto in_order = [&](uint64_t client, uint64_t server, uint64_t a, uint64_t then, uint64_t attempt) {
        const std::lock_guard guard(lock);
        orders[{client, server, a, then}].push_back(attempt);
    };
    // What anybody was told of how many messages an actor has: nobody is told less after that.
    std::array<std::atomic<uint64_t>, 4> known{};
    std::atomic<uint64_t> old{}, asked{};
    const auto tell = [&](uint64_t shard, uint64_t before, const actors::Bytes& answer) {
        const uint64_t n = PackReader(answer).number();
        asked++;
        old += n < before;
        for (uint64_t was = known[shard]; was < n && !known[shard].compare_exchange_weak(was, n);) {}
    };
    // What became of these attempts.
    const auto went = [&](const Expected<void>& st, std::initializer_list<uint64_t> of) {
        const std::lock_guard guard(lock);
        if (st) done.insert(of);
        else if (error_code(st.error()) == ErrorCode::REFUSED) refused.insert(of);
        else if (error_code(st.error()) == ErrorCode::CLOSED) unknown.insert(of);
        else if (!st.error().message().contains("is not open: ")) wrong.push_back(std::string(st.error().message()));
        else refused.insert(of);
    };
    std::vector<std::thread> clients;
    for (int k = 0; k < 5; k++) clients.emplace_back([&, k] {
        std::mt19937_64 dice(seed + uint64_t(k));
        while (!stops) {
            const uint64_t a = actors[dice() % actors.size()], then = dice() % 4 ? 0 : actors[dice() % actors.size()];
            const auto began = std::chrono::steady_clock::now();
            (void)c.call(shard_of(a), [&](Shards& s) {
                const uint64_t attempt = ++attempts;
                in_order(uint64_t(k), 9, a, then, attempt);
                auto r = s.send(a, number(attempt, then));
                went(r, {attempt});
                return r;
            }, 30s, dice() % 2 ? std::optional<size_t>(dice() % 3) : std::nullopt);
            if (const auto s = dice() % 4 ? nullptr : c.at(dice() % 3)) {
                const uint64_t before = known[shard_of(a)];
                if (const auto r = s->ask(a, {})) tell(shard_of(a), before, *r);
            }
            const uint64_t took = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count());
            for (uint64_t was = longest; was < took && !longest.compare_exchange_weak(was, took);) {}
        }
    });
    // Whoever does not wait for one before the next.
    for (int k = 0; k < 2; k++) clients.emplace_back([&, k] {
        std::mt19937_64 dice(seed + 100 + uint64_t(k));
        while (!stops) {
            const uint64_t a = actors[dice() % actors.size()], b = actors[dice() % actors.size()];
            size_t which = dice() % 3;
            if (const auto l = c.leads(shard_of(a)); l >= 0 && dice() % 2) which = size_t(l);
            const auto s = c.at(which);
            if (!s || calls.open() > 300) {
                std::this_thread::sleep_for(1ms);
                continue;
            }
            const auto ran = std::make_shared<std::atomic<int>>();
            const auto saw = [&unseen, ran](const Expected<void>& st) { unseen += bool(st) != (*ran == 1); };
            const uint64_t x = ++attempts, y = ++attempts;
            const uint64_t me = 100 + uint64_t(k);
            switch (dice() % 7) {
            case 0: {
                in_order(me, which, a, 0, x);
                std::vector<Shards::Given> two;
                two.push_back({a, number(x)});
                two.push_back({b, number(y)});
                s->give(std::move(two), calls.of<void>([&went, x, y](Expected<void> st) { went(st, {x, y}); }));
                break;
            }
            case 1: s->look(a, [ran](Body&) { ++*ran; }, calls.of<void>(saw)); break;
            case 2: s->inside(shard_of(a), [ran](Shard&) { ++*ran; }, calls.of<void>(saw)); break;
            case 3: s->room(a, calls.of<uint64_t>([](Expected<uint64_t>) {})); break;
            case 4: s->reserve(1, calls.of<uint64_t>([&](Expected<uint64_t> n) {
                const std::lock_guard guard(lock);
                if (n && !reserved.insert(*n).second) wrong.push_back(std::format("the number {} was given twice", *n));
            })); break;
            case 5: {
                const uint64_t before = known[shard_of(a)];
                s->ask(a, {}, calls.of<actors::Bytes>([&tell, a, before](Expected<actors::Bytes> r) { if (r) tell(shard_of(a), before, *r); }));
                break;
            }
            default:
                in_order(me, which, a, b, x);
                s->send(a, number(x, b), calls.of<void>([&went, x](Expected<void> st) { went(st, {x}); }));
            }
            if (dice() % 4 == 0) std::this_thread::sleep_for(1ms);
        }
    });
    // It takes what went out and was not taken, some of each shard at a time.
    const auto take = [&](uint64_t shard, size_t from, size_t most) {
        std::vector<uint64_t> some;
        {
            const std::lock_guard guard(c.lock);
            for (const auto& [n, attempt]: c.untaken[shard]) if (some.size() < most) some.push_back(n);
            for (const uint64_t n: some) c.tried.emplace(shard, n);
        }
        if (const auto s = c.leading(shard, from)) for (const uint64_t n: some) {
            size_t which = 0;
            for (size_t i = 0; i < 3; i++) if (c.at(i) == s) which = i;
            s->taken(shard, n, calls.of<void>([&c, shard, n, which](Expected<void> st) {
                const std::lock_guard guard(c.lock);
                if (!st) return;
                c.untaken[shard].erase(n);
                c.over[{shard, n}] = which;
            }));
        }
        return some.size();
    };
    clients.emplace_back([&] {
        for (size_t i = 0; takes; i++) {
            take(i % 4, i, 32);
            std::this_thread::sleep_for(10ms);
        }
    });
    std::mt19937_64 dice(seed * 3);
    size_t closed = 0, parted = 0, failed = 0;
    const auto till = std::chrono::steady_clock::now() + 12s;
    while (std::chrono::steady_clock::now() < till) {
        const size_t one = dice() % 3;
        std::this_thread::sleep_for(std::chrono::milliseconds(200 + dice() % 300));
        switch (dice() % 5) {
        case 0:
        case 1:
            c.servers[one].fails = 0;           // else the stop would say so
            c.close(one, dice() % 2);
            closed++;
            std::this_thread::sleep_for(std::chrono::milliseconds(dice() % 600));
            must(c.open(one));
            break;
        case 2:
        case 3:
            c.net.part(one + 1, true);
            parted++;
            std::this_thread::sleep_for(std::chrono::milliseconds(dice() % 1500));
            c.net.part(one + 1, false);
            break;
        default:
            c.servers[one].fails = 1;
            failed++;
        }
    }
    takes = false;
    std::this_thread::sleep_for(200ms);
    for (auto& one: c.servers) one.fails = 0;
    c.net.bad = 0;
    std::this_thread::sleep_for(300ms);
    stops = true;
    for (auto& t: clients) t.join();
    std::string counts;
    {
        const std::lock_guard guard(lock);
        counts = std::format("{} attempts: {} done, {} refused, {} unknown", attempts.load(), done.size(), refused.size(), unknown.size());
    }
    CAPTURE(counts, closed, parted, failed, longest, calls.asked, c.again, c.net.sent, c.net.lost);
    for (size_t i = 0; i < 3; i++) for (const auto& one: c.at(i)->stats()) CHECK(one.useless == "");
    // Nobody asks for anything more. Whoever leads which shard, what goes from one to another comes there, though much was lost before.
    CHECK(in_time_of(20s, [&] {
        const std::lock_guard guard(lock), guard_too(c.lock);
        return std::ranges::all_of(done, [&](uint64_t a) { return c.out.contains(a); });
    }));
    CHECK(in_time_of(20s, [&] { return calls.open() == 0; }));
    if (c.settled.count()) {
        // From now on they lead what the test wants.
        c.settled = {};
        for (size_t i = 0; i < 3; i++) {
            c.close(i, true);
            must(c.open(i));
        }
    }
    const size_t last = dice() % 3;
    REQUIRE(c.gather(last, 4));
    size_t gathered = 0;
    const auto in_time = [&](auto&& what) {
        for (int i = 0; i < 2000; i++) {
            if (what()) return true;
            std::this_thread::sleep_for(5ms);
            for (uint64_t shard = 0; shard < 4; shard++) if (c.leads(shard) != int(last)) {     // a busy machine may bring an election at any time
                gathered++;
                if (!c.gather(last, 4)) return false;
            }
        }
        return false;
    };
    // A new leader hands on all that is not taken, and says of what is that it is.
    REQUIRE(c.gather(last, 4, true));
    size_t left = 0;
    CHECK(in_time([&] {
        const std::lock_guard guard(c.lock);
        left = 0;
        for (const auto& [shard, all]: c.untaken) for (const auto& [n, attempt]: all) if (!c.tried.contains({shard, n})) {
            left++;
            if (!c.handed[last].contains({shard, n})) return false;
        }
        return true;
    }));
    CHECK(left > 0);
    for (uint64_t shard = 0; shard < 4; shard++) take(shard, last, ~size_t{});
    CHECK(in_time([&] { return calls.open() == 0; }));
    REQUIRE(c.gather(last, 4, true));
    for (uint64_t shard = 0; shard < 4; shard++) {
        uint64_t old = 0;
        {
            const std::lock_guard guard(c.lock);
            for (const auto& [at, who]: c.over) if (at.first == shard) old = at.second;
        }
        REQUIRE(old);
        c.at(last)->taken(shard, old, calls.of<void>([&unseen](Expected<void> st) { unseen += !st; }));
    }
    CHECK(in_time([&] { return calls.open() == 0; }));
    CHECK(calls.twice == 0);
    CHECK(unseen == 0);
    CHECK(wrong == std::vector<std::string>());
    const std::lock_guard guard(lock), guard_too(c.lock);
    for (const auto& [shard, all]: c.untaken) CHECK(all.empty());
    CHECK(c.differs == 0);
    CHECK(c.came_back == 0);
    CHECK(c.nonsense == 0);
    size_t missing = 0, twice = 0, ghosts = 0, overtaken = 0, followed = 0;
    for (const auto& [who, all]: orders) {
        std::pair<uint64_t, uint64_t> last{};
        for (const uint64_t a: all) if (done.contains(a) && c.out.contains(a)) {
            const auto at = *c.out[a].begin();
            followed += last.second != 0;
            overtaken += at <= last;
            last = at;
        }
    }
    CHECK(overtaken == 0);
    CHECK(followed > 1000);
    CHECK(old == 0);
    CHECK(asked > 100);
    for (const uint64_t a: done) missing += !c.out.contains(a);
    for (const uint64_t a: refused) ghosts += c.out.contains(a);
    for (const auto& [a, at]: c.out) twice += at.size() != 1;
    CHECK(missing == 0);
    CHECK(ghosts == 0);
    CHECK(twice == 0);
    CHECK(done.size() > 1000);
    CHECK(closed + parted > 5);
    CHECK(longest < 10'000);
}

namespace {

bool in(std::chrono::milliseconds time, auto&& what) { return in_time_of(time, what); }

// An answer that is waited for apart from its call.
struct Told {
    std::shared_ptr<std::promise<Expected<void>>> p = std::make_shared<std::promise<Expected<void>>>();
    std::future<Expected<void>> f = p->get_future();
    std::function<void(Expected<void>)> then() { return [p = p](Expected<void> st) { p->set_value(std::move(st)); }; }
    bool is(std::chrono::milliseconds time = 0ms) { return f.wait_for(time) == std::future_status::ready; }
};

}

namespace {

// How often a server handed a shard over.
uint64_t handed(Cluster& c, size_t server, uint64_t shard) { return c.at(server)->stats()[shard].handed; }

}

// Each server leads its shards, whichever of them come and go. Nobody who calls hears anything of a lead that is handed over.
TEST_CASE("the servers lead about as many shards each", "[shards][copies]")
{
    constexpr size_t SHARDS = 6;
    Cluster c("spread", 1);
    c.settled = 100ms;
    const auto open = [&](size_t i) { must(c.open(i, c.settings(i, SHARDS))); };
    for (size_t i = 0; i < 3; i++) open(i);
    const std::vector<uint64_t> all = c.actors(SHARDS);
    std::atomic<bool> stops{};
    std::atomic<uint64_t> attempts{}, done{}, unknown{};
    std::vector<std::thread> clients;
    for (size_t k = 0; k < 6; k++) clients.emplace_back([&, k] {
        while (!stops) for (const uint64_t a: all) {
            const auto r = c.call(shard_of(a), [&](Shards& s) { return s.send(a, number(++attempts)); }, 30s, k % 2 ? std::optional(k / 2) : std::nullopt);
            done += bool(r);
            unknown += !r;
        }
    });
    const auto spread = [&] {
        for (uint64_t s = 0; s < SHARDS; s++) if (c.leads(s) != int(s % 3)) return false;
        return true;
    };
    CHECK(in(20s, spread));
    CHECK(unknown == 0);
    // It is not there, and is back.
    c.close(1);
    CHECK(in(20s, [&] { return c.leads(1) != -1 && c.leads(4) != -1; }));
    std::this_thread::sleep_for(500ms);
    for (const uint64_t s: {0, 2, 3, 5}) CHECK(c.leads(s) == int(s % 3));
    open(1);
    const uint64_t before = unknown;
    CHECK(in(20s, spread));
    CHECK(unknown == before);
    const uint64_t then = done;
    CHECK(in(20s, [&] { return done > then + 1000; }));
    CHECK(spread());
    stops = true;
    for (auto& t: clients) t.join();
    CHECK(c.differs == 0);
    const std::lock_guard guard(c.lock);
    for (const auto& [attempt, at]: c.out) CHECK(at.size() == 1);
}

TEST_CASE("a shard stays where it is if that is asked for", "[shards][copies]")
{
    Cluster c("stays", 1);                                      // Others::settled is 0
    for (size_t i = 0; i < 3; i++) must(c.open(i));
    REQUIRE(c.gather(2, 4));
    std::this_thread::sleep_for(500ms);
    for (uint64_t s = 0; s < 4; s++) CHECK(handed(c, 2, s) == 0);
}

// It has to be there for so long.
TEST_CASE("a shard goes to a server that has settled", "[shards][copies]")
{
    using Clock = std::chrono::steady_clock;
    Cluster c("settles", 1);
    c.settled = 800ms;
    const auto open = [&](size_t i) { must(c.open(i, c.settings(i, 1))); };
    open(1);
    open(2);
    REQUIRE(in(20s, [&] { return c.leads(0) > 0; }));
    // It is there for a moment, and again after the time that it would have to be there.
    open(0);
    std::this_thread::sleep_for(200ms);
    c.close(0);
    std::this_thread::sleep_for(1000ms);
    REQUIRE(c.leads(0) > 0);
    const auto began = Clock::now();
    open(0);
    CHECK(in(20s, [&] { return c.leads(0) == 0; }));
    CHECK(Clock::now() - began >= 780ms);
    CHECK(Clock::now() - began < 5s);
}

// It answers, and lacks more than a message, which has 1 MiB. The callers would wait for that.
TEST_CASE("a shard does not go to a server that lacks much", "[shards][copies]")
{
    Cluster c("lacks", 1);
    c.settled = 100ms;
    std::atomic<bool> starves{true};
    const Untapped untapped(c.net);
    c.net.gate([&](uint64_t, uint64_t to, const replication::Message* m, const actors::Bytes*) {
        return !(starves && to == 1 && m && m->kind == replication::Message::Kind::ENTRIES && m->count);
    });
    const auto open = [&](size_t i) { must(c.open(i, c.settings(i, 1))); };
    open(1);
    open(2);
    const uint64_t a = c.actors(1)[0];
    for (uint64_t n = 1; n <= 30; n++) {
        auto x = number(n);
        x.resize(50'000);
        must(c.call(0, [&](Shards& s) { return s.send(a, x); }));
    }
    open(0);
    std::this_thread::sleep_for(700ms);
    const int l = c.leads(0);
    REQUIRE(l > 0);
    CHECK(handed(c, size_t(l), 0) == 0);
    starves = false;
    CHECK(in(20s, [&] { return c.leads(0) == 0; }));
    must(c.call(0, [&](Shards& s) { return s.send(a, number(31)); }));
    CHECK(c.differs == 0);
}

// Each try costs the callers some time.
TEST_CASE("a server that never leads for long gets the shard more and more rarely", "[shards][copies]")
{
    using Clock = std::chrono::steady_clock;
    Cluster c("rarely", 1);
    c.settled = 20ms;                                           // so the first wait is 200 ms
    std::atomic<bool> silent{};
    std::mutex lock;
    std::map<uint64_t, Clock::time_point> led;                  // the second one, by the term
    std::map<uint64_t, int64_t> waits;                          // ms from there till it told the first one to lead
    std::map<uint64_t, Clock::time_point> told;                 // when that was
    // The third one never asks to lead: the first two have the lead in turn.
    const Untapped untapped(c.net);
    c.net.gate([&](uint64_t from, uint64_t to, const replication::Message* m, const actors::Bytes*) {
        using Kind = replication::Message::Kind;
        if (m) {
            const std::lock_guard guard(lock);
            if (from == 2 && m->kind == Kind::ENTRIES) led.try_emplace(m->term, Clock::now());
            if (from == 2 && m->kind == Kind::LEAD_NOW && told.try_emplace(m->term, Clock::now()).second) {
                waits.try_emplace(m->term, std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - led.at(m->term)).count());
            }
            if (from == 3 && (m->kind == Kind::PRE_VOTE || m->kind == Kind::VOTE)) return false;
        }
        return !(silent && (from == 1 || to == 1));
    });
    for (size_t i = 0; i < 3; i++) must(c.open(i, c.settings(i, 1)));
    REQUIRE(in(20s, [&] { return c.leads(0) == 0; }));
    // The first one is cut off till the second one leads, and leads again. `gap`: ms from when the second one gave the lead away last till it had it again. If that
    // is longer than it waits, all is forgotten, as is right, and a machine with much to do can make it so.
    int64_t gap = 0;
    const auto goes = [&] {
        const auto times = [&] { const std::lock_guard guard(lock); return std::pair(led.size(), waits.size()); };
        const auto before = times();
        silent = true;
        REQUIRE(in(20s, [&] { return times().first > before.first; }));
        silent = false;
        REQUIRE(in(20s, [&] { return times().second > before.second && c.at(1)->leader(0) == 1 && c.at(0)->leader(0) == 1; }));
        const std::lock_guard guard(lock);
        const auto last = std::prev(told.end());
        gap = last == told.begin() ? 0 : std::chrono::duration_cast<std::chrono::milliseconds>(led.at(last->first) - std::prev(last)->second).count();
        return waits.rbegin()->second;
    };
    std::vector<int64_t> all;
    bool slow = true;
    for (int tries = 0; slow && tries < 8; tries++) {
        if (tries) std::this_thread::sleep_for(std::chrono::milliseconds(2 * all.back()));
        all.clear();
        slow = false;
        (void)goes();                                           // it may have led before that, or not
        for (int k = 0; !slow && k < 4; k++) {
            if (k == 3) std::this_thread::sleep_for(400ms);     // longer than the first wait, and not than the last one
            all.push_back(goes());
            slow = gap >= (k ? 100 << k : 200);
        }
    }
    CAPTURE(all);
    REQUIRE_FALSE(slow);
    for (size_t i = 0; i < all.size(); i++) CHECK(all[i] >= 200 << i);
    // It has led for long, and that is forgotten.
    std::this_thread::sleep_for(std::chrono::milliseconds(2 * all.back()));
    const int64_t once = goes(), twice = goes();
    CAPTURE(once, twice);
    CHECK(once < 1000);
    if (gap < 200) CHECK(twice >= 200);
    CHECK(twice < 1500);
}

// What it saw of the others when it led before is not counted.
TEST_CASE("a server that leads again waits anew before it hands over", "[shards][copies]")
{
    using Clock = std::chrono::steady_clock;
    Cluster c("anew", 1);
    c.settled = 100ms;
    std::atomic<bool> silent{};                                 // nobody hears of the first one's lead, and it hears of the next one's
    std::mutex lock;
    std::map<uint64_t, Clock::time_point> led;                  // the second one, by the term
    std::vector<int64_t> after;                                 // ms from there till it told another one to lead
    const Untapped untapped(c.net);
    c.net.gate([&](uint64_t from, uint64_t, const replication::Message* m, const actors::Bytes*) {
        using Kind = replication::Message::Kind;
        if (!m) return true;
        const std::lock_guard guard(lock);
        if (from == 2 && m->kind == Kind::ENTRIES) led.try_emplace(m->term, Clock::now());
        if (from == 2 && m->kind == Kind::LEAD_NOW) after.push_back(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - led.at(m->term)).count());
        if (from == 3 && (m->kind == Kind::PRE_VOTE || m->kind == Kind::VOTE)) return false;
        return !(silent && from == 1 && m->kind == Kind::ENTRIES);
    });
    for (size_t i = 0; i < 3; i++) must(c.open(i, c.settings(i, 1)));
    REQUIRE(in(20s, [&] { return c.leads(0) == 0; }));
    for (int k = 0; k < 4; k++) {
        std::this_thread::sleep_for(1200ms);                    // it has led for long
        const auto times = [&] { const std::lock_guard guard(lock); return after.size(); };
        const size_t before = times();
        silent = true;
        REQUIRE(in(20s, [&] { const std::lock_guard guard(lock); return !led.empty() && Clock::now() - led.rbegin()->second < 100ms; }));
        silent = false;
        REQUIRE(in(20s, [&] { return times() > before && c.at(1)->leader(0) == 1 && c.at(0)->leader(0) == 1; }));
    }
    const std::lock_guard guard(lock);
    CAPTURE(after);
    CHECK(after.size() >= 4);
    CHECK(std::ranges::min(after) >= 95);
}

// It is told to lead, and never hears that.
TEST_CASE("a server that does not lead when it is told to", "[shards][copies]")
{
    Cluster c("deaf", 1);
    for (size_t i = 0; i < 3; i++) must(c.open(i, c.settings(i, 1)));
    const uint64_t a = c.actors(1)[0];
    for (size_t i = 0; i < 3; i++) c.close(i);
    c.settled = 20ms;
    std::atomic<bool> lost{true};
    const Untapped untapped(c.net);
    c.net.gate([&](uint64_t, uint64_t to, const replication::Message* m, const actors::Bytes*) {
        using Kind = replication::Message::Kind;
        if (m && lost && to == 1 && (m->kind == Kind::VOTE_ANSWER || m->kind == Kind::PRE_VOTE_ANSWER)) return false;       // nor does it come to that by itself
        return !(m && lost && m->kind == Kind::LEAD_NOW);
    });
    for (size_t i = 0; i < 3; i++) must(c.open(i, c.settings(i, 1)));
    REQUIRE(in(20s, [&] { return c.leads(0) > 0; }));
    const auto till = std::chrono::steady_clock::now() + 3s;
    uint64_t n = 0;
    for (; std::chrono::steady_clock::now() < till; std::this_thread::sleep_for(1ms)) {
        Told told;
        c.leading(0, 1)->send(a, number(++n), told.then());
        REQUIRE(told.is(5000ms));                                // each try holds the calls up for 100 ms
    }
    const int l = c.leads(0);
    REQUIRE(l > 0);
    const uint64_t tries = handed(c, size_t(l), 0);             // at 20, 340, 860, 1780, 3500 ms and later, since each takes 100 ms
    CHECK(tries >= 2);
    CHECK(tries <= 5);
    CHECK(n > 100);
    lost = false;
    CHECK(in(20s, [&] { return c.leads(0) == 0; }));
    CHECK(c.differs == 0);
}

namespace {

// With the ticks that a program has: whoever hears of no leader asks to be one after 1 to 2 s.
struct Slow: Cluster {
    std::vector<uint64_t> all;
    uint64_t n{};
    explicit Slow(std::string_view name, size_t shards = 4): Cluster(name, 1)
    {
        for (size_t i = 0; i < 3; i++) start(i, shards);
        all = actors(shards);
    }
    void start(size_t i, size_t shards)
    {
        auto set = settings(i, shards);
        set.others->tick = 100ms;
        must(open(i, set));
    }
    std::chrono::milliseconds stop(size_t i)
    {
        const auto began = std::chrono::steady_clock::now();
        must(at(i)->stop());
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began);
    }
};

}

// Others lead when it has stopped.
TEST_CASE("a server that stops hands its shards over", "[shards][copies]")
{
    Slow c("leaves");
    std::atomic<bool> stops{};
    std::atomic<uint64_t> attempts{1000}, longest{};
    std::vector<std::thread> clients;
    for (size_t k = 0; k < 4; k++) clients.emplace_back([&] {
        while (!stops) for (const uint64_t a: c.all) {
            const auto began = std::chrono::steady_clock::now();
            (void)c.call(shard_of(a), [&](Shards& s) { return s.send(a, number(++attempts)); });
            const uint64_t took = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count());
            for (uint64_t was = longest; was < took && !longest.compare_exchange_weak(was, took);) {}
        }
    });
    std::vector<size_t> led;
    for (size_t round = 0; round < 6; round++) {
        const size_t one = round % 3;
        std::vector<uint64_t> its;
        for (uint64_t s = 0; s < 4; s++) if (c.leads(s) == int(one)) its.push_back(s);
        led.push_back(its.size());
        const auto took = c.stop(one);
        CAPTURE(round, its, took);
        for (const uint64_t s: its) {
            CHECK(in(500ms, [&] { const uint64_t now = c.at((one + 1) % 3)->leader(s); return now && now != one + 1; }));
        }
        CHECK(took < 900ms);
        c.close(one);
        c.start(one, 4);
        // It is not of use to the next one that stops before it has what the others have.
        CHECK(in(20s, [&] { return c.at(one)->leader(0) && c.at(one)->leader(1) && c.at(one)->leader(2) && c.at(one)->leader(3); }));
        std::this_thread::sleep_for(300ms);
    }
    stops = true;
    for (auto& t: clients) t.join();
    CAPTURE(led, longest);
    CHECK(std::ranges::count_if(led, [](size_t n) { return n > 0; }) >= 4);
    CHECK(longest < 900);
    CHECK(c.differs == 0);
    const std::lock_guard guard(c.lock);
    for (const auto& [attempt, at]: c.out) CHECK(at.size() == 1);
}

// Not to the one that has to get much first.
TEST_CASE("a server that stops hands its shards to the one that has most", "[shards][copies]")
{
    for (const size_t starved: {1, 2}) {
        Slow c("most", 1);
        REQUIRE(c.gather(0, 1));
        const Untapped untapped(c.net);
        c.net.gate([&](uint64_t, uint64_t to, const replication::Message* m, const actors::Bytes*) {
            return !(to == starved + 1 && m && m->kind == replication::Message::Kind::ENTRIES && m->count);
        });
        for (int i = 0; i < 5; i++) must(c.call(0, [&](Shards& s) { return s.send(c.all[0], number(++c.n)); }));
        std::this_thread::sleep_for(300ms);
        REQUIRE(c.leads(0) == 0);
        CHECK(c.stop(0) < 900ms);
        c.net.gate(nullptr);                                    // its first entry needs another one
        CHECK(in(700ms, [&] { return c.at(3 - starved)->leader(0) == 3 - starved + 1; }));
    }
}

// Nobody is there to lead: it does not wait for that.
TEST_CASE("the last server stops", "[shards][copies]")
{
    Slow c("last");
    SECTION("that leads, and does not know yet that it is alone") {
        REQUIRE(c.gather(0, 4));
        c.net.gate([](uint64_t, uint64_t, const replication::Message*, const actors::Bytes*) { return false; });
        std::this_thread::sleep_for(450ms);
        for (uint64_t s = 0; s < 4; s++) REQUIRE(c.at(0)->leader(s) == 1);
        CHECK(c.stop(0) < 400ms);
    }
    SECTION("while the others do not answer any more") {
        REQUIRE(c.gather(0, 4));
        c.net.gate([](uint64_t, uint64_t, const replication::Message*, const actors::Bytes*) { return false; });
        const auto took = c.stop(0);                            // it tries, and waits a second at most
        CHECK(took < 1300ms);
    }
    SECTION("and does not hear who leads then") {
        // It waits for that, and not for ever.
        REQUIRE(c.gather(0, 4));
        std::this_thread::sleep_for(300ms);
        c.net.gate([](uint64_t, uint64_t to, const replication::Message* m, const actors::Bytes*) { return !(to == 1 && m && m->kind == replication::Message::Kind::ENTRIES); });
        const auto took = c.stop(0);
        CHECK(took > 900ms);
        CHECK(took < 1300ms);
    }
    SECTION("that does not lead any more") {
        c.close(0);
        c.close(1);
        CHECK(in(20s, [&] { return std::ranges::all_of(std::vector<uint64_t>{0, 1, 2, 3}, [&](uint64_t s) { return c.at(2)->leader(s) != 3; }); }));
        CHECK(c.stop(2) < 400ms);
    }
    SECTION("twice") {
        CHECK(c.stop(0) < 900ms);
        CHECK(c.stop(0) < 100ms);
    }
}

// The others get a turn before its leader writes it. If the leader cannot, they do it, and whoever waited may not hear that nothing was done.
TEST_CASE("a leader that cannot write a turn that the others have", "[shards][copies]")
{
    static std::array<std::atomic<bool>, 3> still;
    const Full disk;
    Cluster c("ghost", 1);
    for (size_t i = 0; i < 3; i++) {
        still[i] = false;
        auto s = c.settings(i, 1);
        s.clock = [i] {
            while (still[i]) std::this_thread::sleep_for(100us);
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        };
        must(c.open(i, s));
    }
    const uint64_t a = c.actors(1)[0];
    must(c.call(0, [&](Shards& s) { return s.send(a, number(1)); }));
    int one = -1;
    REQUIRE(in(10s, [&] { return (one = c.leads(0)) >= 0; }));
    for (int i = 0; i < 3; i++) still[size_t(i)] = i != one;
    std::this_thread::sleep_for(40ms);
    disk.at(0);
    const auto st = c.at(size_t(one))->send(a, number(2));
    disk.room();
    for (auto& s: still) s = false;
    REQUIRE(!st);
    CAPTURE(message_of(st));
    CHECK(error_code(st.error()) == ErrorCode::CLOSED);
    must(c.call(0, [&](Shards& s) { return s.send(a, number(3)); }));
    REQUIRE(in(10s, [&] { const std::lock_guard guard(c.lock); return c.out.contains(3); }));
    const std::lock_guard guard(c.lock);
    CHECK(c.out.contains(2));
    CHECK(c.differs == 0);
}

// It was cut off, and breaks before it knows what became of its last turn.
TEST_CASE("a leader that was cut off and breaks", "[shards][copies]")
{
    const Full disk;
    Cluster c("breaks", 1);
    for (size_t i = 0; i < 3; i++) {
        auto s = c.settings(i, 1);
        s.others->unknown = 60s;
        must(c.open(i, s));
    }
    const uint64_t a = c.actors(1)[0];
    must(c.call(0, [&](Shards& s) { return s.send(a, number(1)); }));
    int one = -1;
    REQUIRE(in(10s, [&] { return (one = c.leads(0)) >= 0; }));
    c.net.part(uint64_t(one) + 1, true);
    const auto was = c.at(size_t(one));
    Told told;
    was->send(a, number(2), told.then());
    REQUIRE(in(10s, [&] { return was->leader(0) != uint64_t(one) + 1 && c.leads(0) >= 0; }));
    must(c.call(0, [&](Shards& s) { return &s == was.get() ? make_error(ErrorCode::REFUSED, "not this one") : s.send(a, number(3)); }));
    CHECK_FALSE(told.is(50ms));
    disk.at(0);
    c.net.part(uint64_t(one) + 1, false);       // what the others have done is to be written now
    const bool failed = in(5s, [&] { return was->stats()[0].failed > 0; });
    disk.room();
    CHECK(failed);
    REQUIRE(told.is(5s));
    const auto st = told.f.get();
    REQUIRE(!st);
    CHECK(error_code(st.error()) == ErrorCode::CLOSED);
    REQUIRE(in(10s, [&] { return was->leader(0) != 0; }));
}

// It does not say that it leads while its shard is not there.
TEST_CASE("a leader that broke and cannot be opened", "[shards][copies]")
{
    const Full disk;
    Cluster c("closed", 1);
    for (size_t i = 0; i < 3; i++) must(c.open(i, c.settings(i, 1)));
    const uint64_t a = c.actors(1)[0];
    REQUIRE(c.gather(0, 1));
    const auto s = c.at(0);
    c.net.part(1, true);
    c.servers[0].other = true;                  // what its log has gives another state now
    disk.at(0);
    Told told;
    s->send(a, number(1), told.then());
    REQUIRE(in(5s, [&] { return s->stats()[0].failed > 0; }));
    CHECK(s->leader(0) == 0);
    const auto st = s->look(a, [](Body&) {});
    REQUIRE(!st);
    CHECK_THAT(message_of(st), ContainsSubstring("has no leader that this server knows of"));
    disk.room();
    c.servers[0].other = false;
    REQUIRE(told.is(5s));
    CHECK(error_code(told.f.get().error()) == ErrorCode::CLOSED);
    c.net.part(1, false);
    REQUIRE(in(10s, [&] { return s->leader(0) != 0; }));
}

// Whoever took something is told so though the shard has always more to do.
TEST_CASE("what is taken of a leader that is never idle", "[shards][copies]")
{
    Cluster c("busy", 1);
    for (size_t i = 0; i < 3; i++) must(c.open(i, c.settings(i, 1)));
    const uint64_t a = c.actors(1)[0];
    REQUIRE(c.gather(0, 1));
    {
        const std::lock_guard guard(c.lock);
        c.keeps = 1'000'000;
    }
    must(c.at(0)->send(a, number(1'000'000)));
    uint64_t left = 0;
    REQUIRE(in(5s, [&] {
        const std::lock_guard guard(c.lock);
        if (!c.untaken[0].empty()) left = c.untaken[0].begin()->first;
        return left != 0;
    }));
    // Each one that is done brings the next.
    std::atomic<bool> stops{};
    std::atomic<uint64_t> n{}, open{};
    const std::function<void()> next = [&] {
        open++;
        c.at(0)->send(a, number(++n), [&](Expected<void>) {
            if (!stops) next();
            open--;
        });
    };
    for (int i = 0; i < 100; i++) next();
    std::this_thread::sleep_for(20ms);
    Told told;
    c.at(0)->taken(0, left, told.then());
    CHECK(told.is(1s));
    CHECK(n > 200);
    stops = true;
    REQUIRE(in(10s, [&] { return open == 0; }));
    REQUIRE(told.is(5s));
    must(told.f.get());
}

// The last turn of a leader that hears nobody comes to the others, who do it under a new one: it is told that it is done, and hands nothing on.
TEST_CASE("a leader that is lost and whose last turn is not", "[shards][copies]")
{
    Cluster c("deaf", 1);
    for (size_t i = 0; i < 3; i++) must(c.open(i, c.settings(i, 2)));
    const auto actors = c.actors(2);
    REQUIRE(c.gather(0, 2));
    c.net.deaf = 1;
    Told given, sent;
    std::vector<Shards::Given> two;
    two.push_back({actors[0], number(1)});
    two.push_back({actors[1], number(2)});
    c.at(0)->give(std::move(two), given.then());
    c.at(0)->send(actors[1], number(3), sent.then());
    REQUIRE(in(10s, [&] { return c.leads(0) > 0 && c.leads(1) > 0 && c.at(0)->leader(0) != 1 && c.at(0)->leader(1) != 1; }));
    c.net.deaf = 0;
    REQUIRE(given.is(900ms));                   // Others::unknown is a second
    CHECK(message_of(given.f.get()) == "no error");
    REQUIRE(sent.is(900ms));
    CHECK(message_of(sent.f.get()) == "no error");
    REQUIRE(c.gather(1, 2));
    CHECK(in(10s, [&] { const std::lock_guard guard(c.lock); return c.out.size() == 3; }));
}

// A message from another shard is in a turn that is undone. Whoever sent it may not hear that it is there.
TEST_CASE("what came from another shard and is lost with the lead", "[shards][copies]")
{
    Cluster c("undone", 1);
    for (size_t i = 0; i < 3; i++) must(c.open(i, c.settings(i, 2)));
    const auto actors = c.actors(2);
    for (uint64_t n = 1; n <= 3; n++) {
        REQUIRE(c.gather(0, 2));
        c.net.part(1, true, 1);
        must(c.at(0)->send(actors[0], number(n, actors[1])));
        REQUIRE(in(10s, [&] { return c.at(0)->leader(1) != 1 && c.leads(1) > 0; }));
        must(c.at(size_t(c.leads(1)))->send(actors[1], number(100 + n)));
        c.net.part(1, false, 1);
        REQUIRE(c.gather(0, 2));
        CHECK(in(10s, [&] { const std::lock_guard guard(c.lock); return c.out.contains(n); }));
    }
    const std::lock_guard guard(c.lock);
    for (const auto& [n, at]: c.out) CHECK(at.size() == 1);
}

// The pause before a message goes again grows while nobody takes it, and is short again after that.
TEST_CASE("a message that was lost goes again soon", "[shards][copies]")
{
    Cluster c("soon", 1);
    for (size_t i = 0; i < 3; i++) must(c.open(i, c.settings(i, 2)));
    const auto actors = c.actors(2);
    uint64_t n = 0;
    const auto away = [&](std::chrono::milliseconds time) {
        REQUIRE(c.gather(0, 2));
        c.net.part(1, true, 1);
        REQUIRE(in(10s, [&] { return c.at(0)->leader(1) != 1 && c.leads(1) > 0; }));
        const auto began = std::chrono::steady_clock::now();
        must(c.at(0)->send(actors[0], number(++n, actors[1])));
        std::this_thread::sleep_for(time);
        c.net.part(1, false, 1);
        REQUIRE(c.gather(0, 2));
        REQUIRE(in(10s, [&] { const std::lock_guard guard(c.lock); return c.out.contains(n); }));
        return std::chrono::steady_clock::now() - began;
    };
    (void)away(1700ms);
    auto best = away(0ms);
    for (int i = 0; i < 3 && best > 1200ms; i++) best = std::min(best, away(0ms));      // an election may take long
    CHECK(best < 1200ms);                       // the longest pause is 1600
}

// One that broke while another one led hands on nothing, and all that is not taken when it leads.
TEST_CASE("a server that broke leads later", "[shards][copies]")
{
    Cluster c("later", 1);
    c.keeps = 1;
    for (size_t i = 0; i < 3; i++) must(c.open(i, c.settings(i, 1)));
    const uint64_t a = c.actors(1)[0];
    REQUIRE(c.gather(0, 1));
    c.servers[1].fails = 1;
    uint64_t n = 0;
    while (c.at(1)->stats()[0].opened_again == 0 && n < 5000) must(c.call(0, [&](Shards& s) { return s.send(a, number(++n)); }));
    REQUIRE(c.at(1)->stats()[0].opened_again == 1);
    CHECK(c.at(1)->stats()[0].failed == 1);
    REQUIRE(in(10s, [&] { return c.at(1)->leader(0) == 1; }));
    for (int i = 0; i < 5; i++) must(c.call(0, [&](Shards& s) { return s.send(a, number(++n)); }));
    {
        const std::lock_guard guard(c.lock);
        CHECK(c.handed[1].empty());
        c.handed[1].clear();
    }
    REQUIRE(c.gather(1, 1));
    CHECK(in(10s, [&] { const std::lock_guard guard(c.lock); return c.handed[1].size() == n; }));
}

// What a store gives is taken in its order, though some was given to a server that did not lead.
TEST_CASE("what is carried to a shard that is led elsewhere", "[shards][copies]")
{
    Cluster c("carried", 1);
    for (size_t i = 0; i < 3; i++) must(c.open(i, c.settings(i, 1)));
    const uint64_t a = c.actors(1)[0];
    REQUIRE(c.gather(0, 1));
    std::set<uint64_t> taken;
    const auto carry = [&](uint64_t n) {
        c.at(0)->carry(n, {a, number(n)}, [&taken, &c, n] {
            const std::lock_guard guard(c.lock);
            taken.insert(n);
        });
    };
    const auto are = [&](std::set<uint64_t> all) { return in(3s, [&] { const std::lock_guard guard(c.lock); return taken == all; }); };
    carry(1);
    REQUIRE(are({1}));
    c.net.part(1, true);
    REQUIRE(in(10s, [&] { return c.at(0)->leader(0) != 1; }));
    carry(2);
    carry(3);
    std::this_thread::sleep_for(50ms);
    c.net.part(1, false);
    REQUIRE(c.gather(0, 1));
    carry(4);                                   // without 2 and 3
    must(c.call(0, [&](Shards& s) { return s.send(a, number(100)); }));
    CHECK(are({1}));
    for (uint64_t n = 2; n <= 5; n++) carry(n);
    CHECK(are({1, 2, 3, 4, 5}));
    carry(3);
    carry(6);
    CHECK(are({1, 2, 3, 4, 5, 6}));
    REQUIRE(in(10s, [&] { const std::lock_guard guard(c.lock); return c.out.size() == 7; }));
    const std::lock_guard guard(c.lock);
    for (const auto& [n, at]: c.out) CHECK(at.size() == 1);
}

// Whoever waits for a leader that lost the others does not wait for ever: nobody knows, and it is told so. The rest is refused at once.
TEST_CASE("a leader that is cut off says that it does not know", "[shards][copies]")
{
    Cluster c("cut", 1);
    for (size_t i = 0; i < 3; i++) must(c.open(i, c.settings(i, 1)));
    const uint64_t a = c.actors(1)[0];
    std::shared_ptr<Shards> was;
    std::promise<Expected<void>> told;
    auto f = told.get_future();
    int one = -1;
    for (uint64_t n = 1; !was; n++) {
        must(c.call(0, [&](Shards& s) { return s.send(a, number(n)); }));
        if (one = c.leads(0); one < 0) continue;
        c.net.part(uint64_t(one) + 1, true);
        was = c.at(size_t(one));
    }
    const auto began = std::chrono::steady_clock::now();
    // Both come at once: the look waits for the turn of what came before it.
    was->inside(0, [](Shard&) { std::this_thread::sleep_for(20ms); }, [](Expected<void>) {});
    std::this_thread::sleep_for(5ms);
    was->send(a, number(1000), [&](Expected<void> st) { told.set_value(std::move(st)); });
    std::promise<Expected<void>> looked;
    auto h = looked.get_future();
    was->look(a, [](Body&) {}, [&](Expected<void> st) { looked.set_value(std::move(st)); });
    std::this_thread::sleep_for(20ms);
    std::this_thread::sleep_for(5ms);           // that turn is under way
    std::promise<Expected<void>> next;
    auto g = next.get_future();
    was->send(a, number(1001), [&](Expected<void> st) { next.set_value(std::move(st)); });      // it is in no turn, and would go to another leader
    REQUIRE(f.wait_for(10s) == std::future_status::ready);
    const auto took = std::chrono::steady_clock::now() - began;
    const auto st = f.get();
    REQUIRE(!st);
    CHECK(error_code(st.error()) == ErrorCode::CLOSED);
    CHECK_THAT(message_of(st), ContainsSubstring("it is not known whether this was done"));
    CHECK(took > 1000ms);                       // Others::unknown, after it saw that it is alone
    CHECK(took < 5s);
    REQUIRE(g.wait_for(500ms) == std::future_status::ready);
    REQUIRE(h.wait_for(0s) == std::future_status::ready);
    CHECK(error_code(h.get().error()) == ErrorCode::REFUSED);
    const auto second = g.get();
    CHECK(error_code(second.error()) == ErrorCode::REFUSED);
    CHECK_THAT(message_of(second), ContainsSubstring("nothing was done"));
    CHECK(error_code(was->send(a, number(1002)).error()) == ErrorCode::REFUSED);
    // The others have gone on, and then all three do.
    must(c.call(0, [&](Shards& s) { return &s == was.get() ? make_error(ErrorCode::REFUSED, "not this one") : s.send(a, number(2000)); }));
    c.net.part(uint64_t(one) + 1, false);
    was.reset();
    REQUIRE(c.gather(size_t(one), 1));
    must(c.call(0, [&](Shards& s) { return s.send(a, number(2001)); }));
    const std::lock_guard guard(c.lock);
    CHECK(c.out.contains(2000));
    CHECK_FALSE(c.out.contains(1001));
    CHECK_FALSE(c.out.contains(1002));
    CHECK(c.differs == 0);
}

// The time for which a thread does nothing is one tick, however long: when all of them wake up, the leader leads.
TEST_CASE("servers that all stand still for a while", "[shards][copies]")
{
    static std::atomic<bool> still;
    still = false;
    Cluster c("still", 1);
    for (size_t i = 0; i < 3; i++) {
        auto s = c.settings(i, 1);
        s.clock = [] {
            while (still) std::this_thread::sleep_for(100us);
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        };
        must(c.open(i, s));
    }
    const uint64_t a = c.actors(1)[0];
    size_t lost = 0;
    // A busy machine may bring an election by itself, but not each time.
    for (int round = 0; round < 5; round++) {
        must(c.call(0, [&](Shards& s) { return s.send(a, number(uint64_t(round) + 1)); }));
        int one = c.leads(0);
        for (; one < 0; one = c.leads(0)) std::this_thread::sleep_for(1ms);
        still = true;
        std::this_thread::sleep_for(1500ms);
        still = false;
        bool there = true;
        for (int i = 0; i < 200; i++, std::this_thread::sleep_for(1ms)) there = there && c.leads(0) == one;
        lost += !there;
    }
    CHECK(lost < 3);
}

// What others send waits for a thread that is held up, but not all of it.
TEST_CASE("a thread that is held up while others send much", "[shards][copies]")
{
    static std::atomic<bool> still;
    still = false;
    struct Counts final: Links {
        std::mutex lock;
        Take take;
        std::atomic<size_t> answers{};
        Expected<void> start(Take t, Hear) override
        {
            const std::lock_guard guard(lock);
            take = std::move(t);
            return {};
        }
        void send(uint64_t, replication::Message m) override { answers += m.kind == replication::Message::Kind::PRE_VOTE_ANSWER; }
        void tell(uint64_t, uint64_t, actors::Bytes) override {}
        void stop() noexcept override
        {
            const std::lock_guard guard(lock);
            take = {};
        }
    };
    Cluster c("much", 1);
    const auto links = std::make_shared<Counts>();
    auto s = c.settings(0, 1);
    s.others->links = links;
    s.clock = [] {
        while (still) std::this_thread::sleep_for(100us);
        return int64_t{1};
    };
    must(c.open(0, s));
    replication::Message m;
    m.kind = replication::Message::Kind::PRE_VOTE;
    m.from = 2;
    m.to = 1;
    m.term = 1;
    const auto ask = [&](size_t n) {
        const size_t was = links->answers;
        still = true;
        std::this_thread::sleep_for(100ms);
        for (size_t i = 0; i < n; i++) links->take(0, m);
        links->take(7, m);                      // there is no such shard
        still = false;
        std::this_thread::sleep_for(500ms);
        return links->answers - was;
    };
    CHECK(ask(10) == 10);
    const size_t many = ask(20'000);
    CHECK(many >= 1000);
    CHECK(many < 2000);
    c.close(0);
}

// One shard's messages for another that is led elsewhere stay where they are. When both are led by one server they come, and not by a thousand for each pause.
TEST_CASE("much that waits for another shard's leader", "[shards][copies]")
{
    Cluster c("backlog", 1);
    for (size_t i = 0; i < 3; i++) {
        auto s = c.settings(i, 2);
        s.others->tick = 50ms;
        must(c.open(i, s));
    }
    const auto actors = c.actors(2);
    REQUIRE(c.gather(0, 2));
    // A few that this server sent and another one was told of: they are nobody's here.
    c.net.part(1, true, 1);
    while (c.at(0)->leader(1) == 1 || c.leads(1) < 0) std::this_thread::sleep_for(1ms);
    for (uint64_t n = 1; n <= 10; n++) must(c.at(0)->send(actors[0], number(1'000'000 + n, actors[1])));
    REQUIRE(c.leads(1) > 0);
    REQUIRE(c.gather(size_t(c.leads(1)), 2));
    REQUIRE(in(10s, [&] {
        const auto s = c.at(size_t(c.leads(0)));
        uint64_t gone = 0;
        Told told;
        s->inside(0, [&](Shard& x) { gone = x.let_go(); }, told.then());
        const bool ok = bool(told.f.get());
        if (gone < 10) (void)s->send(actors[0], number(2'000'000));      // it is written down with a turn
        return ok && gone >= 10;
    }));
    c.net.part(1, false, 1);
    REQUIRE(c.gather(0, 2));
    // The second one goes.
    c.net.part(1, true, 1);
    while (c.at(0)->leader(1) == 1 || c.leads(1) < 0) std::this_thread::sleep_for(1ms);
    constexpr uint64_t MANY = 12'000;
    Calls calls;
    std::atomic<uint64_t> done{};
    for (uint64_t n = 1; n <= MANY; n++) {
        while (calls.open() > 500) std::this_thread::sleep_for(100us);
        must(c.call(0, [&](Shards& s) -> Expected<void> {
            s.send(actors[0], number(n, actors[1]), calls.of<void>([&](Expected<void> st) { done += bool(st); }));
            return {};
        }));
    }
    while (calls.open()) std::this_thread::sleep_for(1ms);
    REQUIRE(done == MANY);
    {
        const std::lock_guard guard(c.lock);
        CHECK(c.out.lower_bound(1'000'000) == c.out.begin());       // but those before
    }
    c.net.part(1, false, 1);
    REQUIRE(c.gather(0, 2));
    const auto count = [&] { const std::lock_guard guard(c.lock); return size_t(std::distance(c.out.begin(), c.out.upper_bound(MANY))); };
    const auto till = std::chrono::steady_clock::now() + 30s;
    while (!count() && std::chrono::steady_clock::now() < till) std::this_thread::sleep_for(1ms);
    const auto began = std::chrono::steady_clock::now();
    while (count() < MANY && std::chrono::steady_clock::now() < till) std::this_thread::sleep_for(1ms);
    const auto took = std::chrono::steady_clock::now() - began;
    CHECK(count() == MANY);
    CHECK(took < 4s);                           // 12 pauses are 6 s and more
}

// SC6 in a directory: the shard stops on that server, says why, and the others go on.
TEST_CASE("a directory of a server that does something else", "[shards][copies]")
{
    Cluster c("other", 1);
    c.servers[2].other = true;
    for (size_t i = 0; i < 3; i++) {
        auto set = c.settings(i, 1);
        set.others->state_again = 4000ms;
        must(c.open(i, set));
    }
    // Another one leads.
    for (int i = 0; i < 2000 && (!c.at(0)->leader(0) || c.at(0)->leader(0) == 3); i++) {
        if (c.at(0)->leader(0) == 3) {
            c.net.part(3, true);
            for (int k = 0; k < 1000 && c.at(0)->leader(0) == 3; k++) std::this_thread::sleep_for(5ms);
            c.net.part(3, false);
        }
        std::this_thread::sleep_for(5ms);
    }
    const uint64_t a = c.actors(1)[0];
    uint64_t n = 0;
    const auto stats = [&] { return c.at(2)->stats()[0]; };
    const auto until = [&](const std::function<bool(const Shards::Stats&)>& is) {
        return in(20s, [&] { must(c.call(0, [&](Shards& s) { return s.send(a, number(++n)); })); return is(stats()); });
    };
    // It gets the state of the leader, and does the same again. Then it stays out for a while.
    const auto began = std::chrono::steady_clock::now();
    REQUIRE(until([](const auto& s) { return s.replaced == 1; }));
    CHECK(stats().opened_again == 1);
    REQUIRE(until([](const auto& s) { return !s.useless.empty(); }));
    auto st = stats();
    CHECK(st.failed == 2);
    CHECK(st.replaced == 1);
    CHECK_THAT(st.why, ContainsSubstring("made something else here"));
    CHECK(st.useless == st.why);
    std::this_thread::sleep_for(1000ms);
    REQUIRE(std::chrono::steady_clock::now() - began < 4000ms);
    CHECK(stats().replaced == 1);
    CHECK(c.at(0)->stats()[0].failed + c.at(1)->stats()[0].failed == 0);
    // It hears who leads meanwhile, and passes calls on.
    c.servers[2].other = false;                                 // the right program, when its actors are made again
    for (int i = 0; i < 20; i++) {
        const auto begins = std::chrono::steady_clock::now();
        must(c.at(2)->send(a, number(++n)));
        CHECK(std::chrono::steady_clock::now() - begins < 700ms);
    }
    CHECK(message_of(c.at(2)->look(a, [](Body&) {})) != "no error");
    // When the time is over it asks once more.
    REQUIRE(until([](const auto& s) { return s.replaced == 2 && s.useless.empty(); }));
    CHECK(std::chrono::steady_clock::now() - began > 4000ms);
    for (int i = 0; i < 20; i++) must(c.at(2)->send(a, number(++n)));
    CHECK(stats().useless.empty());
    CHECK(stats().failed == 2);
    // It may lead now.
    for (int i = 0; i < 100 && c.leads(0) != 2; i++) {
        const int was = c.leads(0);
        if (was >= 0) {
            c.net.deaf = uint64_t(was) + 1;
            REQUIRE(in(10s, [&] { return c.leads(0) != was; }));
            c.net.deaf = 0;
        }
        REQUIRE(in(10s, [&] { return c.leads(0) >= 0; }));
    }
    CHECK(c.leads(0) == 2);
    must(c.call(0, [&](Shards& s) { return s.send(a, number(++n)); }));
    for (int i = 0; i < 100 && c.leads(0) == 2; i++) {
        c.net.deaf = 3;
        std::this_thread::sleep_for(300ms);
        c.net.deaf = 0;
        REQUIRE(in(10s, [&] { return c.leads(0) >= 0; }));
    }
    REQUIRE(in(10s, [&] { return c.leads(0) >= 0 && c.at(2)->leader(0) == uint64_t(c.leads(0)) + 1; }));
    // What an older leader said comes late.
    const uint64_t leads = c.at(2)->leader(0);
    REQUIRE((leads == 1 || leads == 2));
    c.net.part(3, true);
    std::this_thread::sleep_for(20ms);
    replication::Message m;
    m.kind = replication::Message::Kind::ENTRIES;
    m.from = 3 - leads;
    m.to = 3;
    m.term = 1;
    c.net.say(0, m);
    std::this_thread::sleep_for(50ms);
    CHECK(c.at(2)->leader(0) != m.from);
}

// Its shards lack what the logs have no more. The others go on while it gets their states.
// The leader's thread reads up to eight pieces of 1 MiB at once: 40 to 100 ms with the checks of a debug build, ten times that with a sanitizer.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr auto SOON = 5s;
#else
constexpr auto SOON = 1s;
#endif

TEST_CASE("a directory that was away for long", "[shards][copies]")
{
    Cluster c("away", 1);
    c.keep = 10;
    for (size_t i = 0; i < 3; i++) must(c.open(i));
    const std::vector<uint64_t> all = c.actors(4);
    uint64_t n = 0;
    const auto rounds = [&](int k) {
        for (; k; k--) for (const uint64_t a: all) {
            const auto began = std::chrono::steady_clock::now();
            must(c.call(shard_of(a), [&](Shards& s) { return s.send(a, number(++n)); }));
            CHECK(std::chrono::steady_clock::now() - began < SOON);
        }
    };
    {
        // What nobody takes stays in the states.
        const std::lock_guard guard(c.lock);
        c.keeps = 1;
    }
    rounds(20);
    c.close(2);
    // Another one leads what it led.
    for (const uint64_t a: all) must(c.call(shard_of(a), [&](Shards& s) { return s.send(a, number(++n)); }));
    std::atomic<int> done{};
    for (int i = 0; i < 100; i++) {
        std::vector<std::future<void>> ends;
        for (const uint64_t a: all) {
            for (int k = 0; k < 100; k++) {
                const auto told = std::make_shared<std::promise<void>>();
                ends.push_back(told->get_future());
                if (const auto s = c.leading(shard_of(a), 0)) s->send(a, number(++n), [told, &done](Expected<void> st) { done += bool(st); told->set_value(); });
                else told->set_value();
            }
        }
        for (auto& f: ends) f.get();
    }
    CHECK(done == 40'000);
    must(c.open(2));
    const auto states = [&] {
        std::vector<uint64_t> all;
        for (const auto& s: c.at(2)->stats()) all.push_back(s.replaced);
        return all;
    };
    CHECK(in(10s, [&] {
        rounds(1);
        return std::ranges::min(states()) > 0;
    }));
    REQUIRE(states() == std::vector<uint64_t>(4, 1));
    for (const auto& s: c.at(2)->stats()) {
        CHECK(s.failed == 0);
        CHECK(s.loss.empty());
    }
    // It leads all of them, and has what the others had.
    REQUIRE(c.gather(2, 4));
    rounds(5);
    c.close(0);
    rounds(5);
    CHECK(c.differs == 0);
    for (const auto& s: c.at(2)->stats()) CHECK(s.replaced == 1);
}

namespace {

// 20 KB for an actor that does not look at them, so many times.
void much(Cluster& c, uint64_t actor, int times)
{
    for (; times; times--) {
        auto bytes = number(1'000'000 + uint64_t(times));
        bytes.resize(20'000);
        must(c.call(shard_of(actor), [&](Shards& s) { return s.send(actor, bytes); }));
    }
}

}

// The one hour that a shard waits before it asks for another state is for one that was wrong before.
TEST_CASE("a state for a server that lacked entries is no second try", "[shards][copies]")
{
    Cluster c("lacked", 1);
    const auto open = [&](size_t i) {
        auto set = c.settings(i, 1);
        set.others->keep_bytes = 200'000;
        set.shard.point_bytes = 1;
        set.shard.loaded = 0;                                   // an actor is made again for each turn
        must(c.open(i, set));
    };
    for (size_t i = 0; i < 3; i++) open(i);
    const uint64_t a = c.actors(1)[0];
    c.close(2);
    much(c, a, 60);
    open(2);
    const auto stats = [&] { return c.at(2)->stats()[0]; };
    REQUIRE(in(20s, [&] { return stats().replaced == 1; }));
    CHECK(stats().failed == 0);
    // It is wrong now, for the first time.
    REQUIRE(in(20s, [&] { return c.leads(0) == 0 || c.leads(0) == 1; }));
    c.servers[2].other = true;
    uint64_t n = 0;
    CHECK(in(20s, [&] { must(c.call(0, [&](Shards& s) { return s.send(a, number(++n)); })); return stats().failed == 1; }));
    CHECK(in(10s, [&] { return stats().replaced == 2; }));
}

// The log that would say what became of a call is gone with the state that comes.
TEST_CASE("a call whose end is not known when a state comes", "[shards][copies]")
{
    Cluster c("unknown", 1);
    for (size_t i = 0; i < 3; i++) {
        auto set = c.settings(i, 1);
        set.others->keep_bytes = 1;
        set.others->unknown = 60s;
        set.shard.point_bytes = 1;
        must(c.open(i, set));
    }
    const uint64_t a = c.actors(1)[0];
    REQUIRE(in(10s, [&] { return c.leads(0) >= 0; }));
    const size_t l = size_t(c.leads(0));
    c.net.part(l + 1, true);
    std::promise<Expected<void>> told;
    auto end = told.get_future();
    c.at(l)->send(a, number(1), [&](Expected<void> st) { told.set_value(std::move(st)); });
    REQUIRE(in(20s, [&] { return c.at((l + 1) % 3)->leader(0) != l + 1 && c.leading(0, l + 1) != c.at(l) && c.at((l + 1) % 3)->leader(0); }));
    // Only the others are asked.
    for (int i = 0, n = 0; i < 30; n++) {
        REQUIRE(n < 10'000);
        auto bytes = number(100 + uint64_t(i));
        bytes.resize(20'000);
        if (c.at((l + 1 + n % 2) % 3)->send(a, bytes)) i++;
        else std::this_thread::sleep_for(1ms);
    }
    CHECK(end.wait_for(0s) == std::future_status::timeout);
    c.net.part(l + 1, false);
    REQUIRE(in(20s, [&] { return c.at(l)->stats()[0].replaced == 1; }));
    REQUIRE(end.wait_for(5s) == std::future_status::ready);
    const auto st = end.get();
    REQUIRE_FALSE(st);
    CHECK(error_code(st.error()) == ErrorCode::CLOSED);
    std::this_thread::sleep_for(50ms);
    const std::lock_guard guard(c.lock);
    CHECK_FALSE(c.out.contains(1));
}

// Whoever asks for it is to ask again, and finds it with the server that leads then. All other calls have their end.
TEST_CASE("a leader that can't read an actor's row", "[shards][copies]")
{
    Cluster c("unreadable", 1);
    const auto settings = [&](size_t i) {
        auto set = c.settings(i, 1);
        set.shard.point_bytes = 1;                              // nearly all is in the store, and not taken from the log
        return set;
    };
    for (size_t i = 0; i < 3; i++) must(c.open(i, settings(i)));
    const uint64_t a = c.actors(1)[0], b = must(c.call(0, [](Shards& s) { return s.make("echo@1"); }));
    uint64_t n = 0;
    for (int i = 0; i < 10; i++) for (const uint64_t x: {a, b}) must(c.call(0, [&](Shards& s) { return s.send(x, number(++n)); }));
    for (int i = 0; i < 10; i++) must(c.call(0, [&](Shards& s) { return s.send(b, number(++n)); }));
    c.close(1);
    write_row(must(store::SharedDevice::open(must(store::FileDevice::open(c.dir(1) + "/shards.data", {}))))->part(0), 2, number_of(a), 1'000'000, std::vector<uint8_t>{0xff});
    must(c.open(1, settings(1)));
    REQUIRE(c.gather(1, 1));
    const auto s = c.at(1);
    CHECK(s->stats()[0].failed == 0);
    Calls calls;
    std::mutex lock;
    std::set<uint64_t> done, refused;
    const auto ask = [&](uint64_t actor) {
        const uint64_t attempt = ++n;
        s->send(actor, number(attempt), calls.of<void>([&, attempt](Expected<void> st) {
            const std::lock_guard guard(lock);
            if (st) done.insert(attempt);
            else if (error_code(st.error()) == ErrorCode::REFUSED) refused.insert(attempt);
        }));
        return attempt;
    };
    for (int i = 0; i < 100; i++) ask(b);
    const uint64_t bad = ask(a);
    for (int i = 0; i < 100; i++) ask(b);
    REQUIRE(in(20s, [&] { return calls.open() == 0; }));
    CHECK(calls.twice == 0);
    CHECK(refused.contains(bad));
    must(c.call(0, [&](Shards& x) { return x.send(a, number(++n)); }));
    done.insert(n);
    REQUIRE(in(20s, [&] { return s->stats()[0].replaced == 1; }));
    CHECK(s->stats()[0].failed == 1);
    CHECK_THAT(s->stats()[0].why, ContainsSubstring("queue of the actor"));
    // It leads again, with what it was given.
    REQUIRE(c.gather(1, 1));
    must(s->send(a, number(++n)));
    done.insert(n);
    REQUIRE(in(10s, [&] { const std::lock_guard guard(c.lock); return c.out.contains(n); }));
    const std::lock_guard guard(c.lock);
    for (const uint64_t x: done) CHECK(c.out[x].size() == 1);
    for (const uint64_t x: refused) CHECK_FALSE(c.out.contains(x));
    CHECK(c.differs == 0);
}

TEST_CASE("whose copy a directory is", "[shards][copies]")
{
    Cluster c("whose", 1);
    must(c.open(0));
    CHECK(c.at(0)->leader(0) == 0);
    CHECK_THAT(message_of(c.at(0)->make("echo@1")), ContainsSubstring("has no leader that this server knows of"));
    c.close(0);
    CHECK(fs::exists(fs::path(c.dir(0)) / "shards.group"));

    const auto open = [&](size_t i, const std::function<void(Shards::Settings&)>& other) {
        auto s = c.settings(i);
        other(s);
        const auto st = c.open(i, s);
        c.close(i);
        return message_of(st);
    };
    CHECK_THAT(open(0, [](auto& s) { s.others->group = "b"; }), ContainsSubstring("are the shards of \"group a test server 1\", and are opened as those of \"group b server 1\""));
    CHECK_THAT(open(0, [](auto& s) { s.others->self = 2; }), ContainsSubstring("server 2"));
    CHECK_THAT(open(0, [](auto& s) { s.others.reset(); }), ContainsSubstring("of a directory that no other server has"));
    CHECK(open(0, [](auto&) {}) == "no error");
    for (const auto& bad: std::vector<std::function<void(Shards::Settings&)>>{
        [](auto& s) { s.others->self = 4; }, [](auto& s) { s.others->self = 0; }, [](auto& s) { s.others->servers = {1, 2, 2}; },
        [](auto& s) { s.others->servers = {0, 1, 2}; }, [](auto& s) { s.others->group = ""; }, [](auto& s) { s.others->group = "a\nb"; }, [](auto& s) { s.others->links.reset(); }}) {
        CHECK_THAT(open(1, bad), ContainsSubstring("needs a way to them"));
    }
    // One that was made alone.
    CHECK(open(1, [](auto& s) { s.others.reset(); }) == "no error");
    CHECK_THAT(open(1, [](auto&) {}), ContainsSubstring("of a directory that no other server has"));
}

// ---- Calls that are passed on (SC-c)

namespace {

uint64_t count_of(const actors::Bytes& answer) { return PackReader(answer).number(); }

// What a shard keeps of those that call it by numbers.
std::vector<std::string> callers_of(Shards& s, uint64_t shard)
{
    std::vector<std::string> all;
    Told told;
    s.inside(shard, [&](Shard& x) { all = x.callers(); }, told.then());
    must(told.f.get());
    return all;
}

// The lead of this shard goes to another server than the one that has it.
int move_away(Cluster& c, uint64_t shard)
{
    const int was = c.leads(shard);
    c.net.part(uint64_t(was) + 1, true, shard);
    REQUIRE(in(10s, [&] { return c.leads(shard) >= 0 && c.leads(shard) != was && c.at(size_t(was))->leader(shard) != uint64_t(was) + 1; }));
    c.net.part(uint64_t(was) + 1, false, shard);
    return c.leads(shard);
}

}

TEST_CASE("every call at a server that does not lead", "[shards][copies]")
{
    Cluster c("passed", 1);
    for (size_t i = 0; i < 3; i++) must(c.open(i, c.settings(i, 2)));
    REQUIRE(c.gather(0, 2));
    const auto s = c.at(1);
    const uint64_t a = must(s->make("echo@1")), b = must(s->make("echo@1"));
    REQUIRE(shard_of(a) != shard_of(b));
    must(s->send(a, number(1)));
    CHECK(count_of(must(s->ask(a, {}))) == 1);
    CHECK(count_of(must(c.at(0)->ask(a, {}))) == 1);
    const auto odd = s->ask(a, {'x'});
    REQUIRE(!odd);
    CHECK(error_code(odd.error()) == ErrorCode::PARSE_ERROR);
    CHECK(message_of(odd) == "what is \"x\"?");
    const uint64_t nobody = actor_of(shard_of(a), 99'999'999);
    CHECK(error_code(s->ask(nobody, {}).error()) == ErrorCode::NOT_FOUND);
    CHECK(error_code(s->send(nobody, number(100)).error()) == ErrorCode::NOT_FOUND);

    const auto room = [&](Shards& at, uint64_t actor) {
        std::promise<Expected<uint64_t>> p;
        at.room(actor, [&](Expected<uint64_t> n) { p.set_value(std::move(n)); });
        return p.get_future().get();
    };
    CHECK(must(room(*s, a)) == must(room(*c.at(0), a)));
    CHECK(error_code(room(*s, nobody).error()) == ErrorCode::NOT_FOUND);

    std::promise<Expected<uint64_t>> reserved;
    s->reserve(2, [&](Expected<uint64_t> n) { reserved.set_value(std::move(n)); });
    const uint64_t first = must(reserved.get_future().get());
    const auto make_as = [&](uint64_t actor, uint64_t attempt) {
        Told t;
        s->make("echo@1", actor, number(attempt), t.then());
        return t.f.get();
    };
    must(make_as(first, 2));
    CHECK(error_code(make_as(first, 101).error()) == ErrorCode::CONFLICT);
    CHECK(error_code(s->send(first + 1, number(102)).error()) == ErrorCode::NOT_FOUND);

    const auto give = [&](std::vector<Shards::Given> all) {
        Told t;
        s->give(std::move(all), t.then());
        return t.f.get();
    };
    {
        std::vector<Shards::Given> all;
        all.push_back({first, number(3)});
        all.push_back({shard_of(first) == shard_of(a) ? b : a, number(4)});
        all.push_back({first + 1, number(5), "echo@1"});
        must(give(std::move(all)));
        // All of them have it when that is said.
        CHECK(count_of(must(s->ask(shard_of(first) == shard_of(a) ? b : a, {}))) == (shard_of(first) == shard_of(a) ? 1 : 2));
        std::vector<Shards::Given> none;
        none.push_back({a, number(103)});
        none.push_back({nobody, number(104)});
        CHECK(error_code(give(std::move(none)).error()) == ErrorCode::NOT_FOUND);
    }

    Told follows;
    s->follow("echo@2", follows.then());
    must(follows.f.get());
    std::promise<Expected<Shards::Types>> types;
    s->types([&](Expected<Shards::Types> t) { types.set_value(std::move(t)); }, true);
    const auto t = must(types.get_future().get());
    CHECK(t.actors == std::map<std::string, uint64_t, std::less<>>{{"echo@2", 4}});
    CHECK(t.told == std::map<std::string, std::string, std::less<>>{{"echo", "echo@2"}});

    s->lose(a, "nobody wants it", number(105));
    must(s->send(a, number(6)));                // that one is done then too
    std::vector<std::string> why;
    Told refused;
    c.at(0)->inside(shard_of(a), [&](Shard& x) {
        must(x.refused([&](const Shard::Refused& r) {
            why.push_back(std::format("{} {} {}", r.actor == a, r.why, PackReader(r.bytes).number()));
            return true;
        }));
    }, refused.then());
    must(refused.f.get());
    CHECK(why == std::vector<std::string>{"true nobody wants it 105"});

    // What went out is taken wherever that is said.
    {
        const std::lock_guard guard(c.lock);
        c.keeps = 1;
    }
    must(s->send(a, number(7)));
    REQUIRE(in(5s, [&] { const std::lock_guard guard(c.lock); return !c.untaken[shard_of(a)].empty(); }));
    uint64_t left = 0;
    {
        const std::lock_guard guard(c.lock);
        left = c.untaken[shard_of(a)].begin()->first;
        c.keeps = 0;
    }
    Told taken;
    s->taken(shard_of(a), left, taken.then());
    REQUIRE(taken.is(5s));
    must(taken.f.get());

    // A function stays here.
    for (const auto& st: {s->look(a, [](Body&) { FAIL("it is not led here"); }), [&] {
        Told t;
        s->inside(shard_of(a), [](Shard&) { FAIL("it is not led here"); }, t.then());
        return t.f.get();
    }()}) {
        REQUIRE(!st);
        CHECK(error_code(st.error()) == ErrorCode::REFUSED);
        CHECK_THAT(message_of(st), ContainsSubstring("is led by the server 1"));
    }
    REQUIRE(in(5s, [&] { const std::lock_guard guard(c.lock); return c.out.size() >= 7; }));
    std::this_thread::sleep_for(50ms);
    const std::lock_guard guard(c.lock);
    for (uint64_t n = 1; n <= 7; n++) CHECK((c.out.contains(n) && c.out[n].size() == 1));
    CHECK(c.out.size() == 7);
}

// SC2: the answers are lost, and the calls come again and again.
TEST_CASE("calls whose answers are lost are done once", "[shards][copies]")
{
    Cluster c("mute", 1);
    for (size_t i = 0; i < 3; i++) {
        auto s = c.settings(i, 1);
        s.others->unknown = 60s;
        must(c.open(i, s));
    }
    REQUIRE(c.gather(0, 1));
    const auto s = c.at(1);
    const uint64_t a = must(s->make("echo@1"));
    std::promise<Expected<uint64_t>> reserved;
    s->reserve(1, [&](Expected<uint64_t> n) { reserved.set_value(std::move(n)); });
    const uint64_t later = must(reserved.get_future().get());
    c.net.mute(1, 2, true);
    std::vector<Told> sent(100);
    for (size_t i = 0; i < 50; i++) s->send(a, number(i + 1), sent[i].then());
    Told early;
    s->send(later, number(1000), early.then());                 // there is no such actor yet
    std::promise<Expected<uint64_t>> made;
    s->make("echo@1", [&](Expected<uint64_t> n) { made.set_value(std::move(n)); });
    for (size_t i = 50; i < 100; i++) s->send(a, number(i + 1), sent[i].then());
    REQUIRE(in(10s, [&] { const std::lock_guard guard(c.lock); return c.out.size() == 100; }));
    Told as;
    c.at(0)->make("echo@1", later, number(200), as.then());
    must(as.f.get());
    std::this_thread::sleep_for(500ms);         // they come again some times
    for (Told& t: sent) CHECK_FALSE(t.is());
    CHECK_FALSE(early.is());
    // All of it is kept for a server that has said nothing of having it.
    const auto kept = callers_of(*c.at(0), 0);
    REQUIRE(kept.size() == 1);
    CHECK_THAT(kept[0], ContainsSubstring(" 53=") && ContainsSubstring(" 54="));
    SECTION("the same server answers") {}
    SECTION("the next one does")
    {
        // The leader that did them is gone, and another one answers.
        REQUIRE(c.gather(2, 1));
    }
    SECTION("this one does, as the next leader") { REQUIRE(c.gather(1, 1)); }
    c.net.mute(1, 2, false);
    for (Told& t: sent) {
        REQUIRE(t.is(10s));
        CHECK(message_of(t.f.get()) == "no error");
    }
    REQUIRE(early.is(10s));
    CHECK(error_code(early.f.get().error()) == ErrorCode::NOT_FOUND);
    const uint64_t b = must(made.get_future().get());
    CHECK(b != a);
    CHECK(count_of(must(s->ask(a, {}))) == 100);
    must(s->send(b, number(201)));
    REQUIRE(in(5s, [&] { const std::lock_guard guard(c.lock); return c.out.contains(201); }));
    {
        const std::lock_guard guard(c.lock);
        CHECK(c.out.size() == 102);
        for (const auto& [n, at]: c.out) CHECK(at.size() == 1);
        CHECK_FALSE(c.out.contains(1000));
    }
    // It has the answers now, and the shard forgets them.
    REQUIRE(c.gather(0, 1));
    must(s->send(a, number(202)));
    must(s->send(a, number(203)));
    const auto now = callers_of(*c.at(0), 0);
    REQUIRE(now.size() == 1);
    CHECK_THAT(now[0], !ContainsSubstring("="));
}

// Whoever waited too long is told that nobody knows. The call is done before the next one that is answered, or never.
TEST_CASE("a call that nobody answered is not done later", "[shards][copies]")
{
    Cluster c("late", 1);
    for (size_t i = 0; i < 3; i++) {
        auto s = c.settings(i, 1);
        s.others->unknown = 500ms;
        must(c.open(i, s));
    }
    const uint64_t a = c.actors(1)[0];
    REQUIRE(c.gather(0, 1));
    const auto s = c.at(1);
    must(s->send(a, number(1)));
    const auto closed = [&](uint64_t n) {
        const auto began = std::chrono::steady_clock::now();
        const auto st = s->send(a, number(n));
        REQUIRE(!st);
        CHECK(error_code(st.error()) == ErrorCode::CLOSED);
        CHECK_THAT(message_of(st), ContainsSubstring("it is not known whether this was done"));
        const auto took = std::chrono::steady_clock::now() - began;
        CHECK(took >= 500ms);
        CHECK(took < 2s);
    };
    // It never came there.
    c.net.mute(2, 1, true);
    std::promise<Expected<actors::Bytes>> asked;
    s->ask(a, {}, [&](Expected<actors::Bytes> r) { asked.set_value(std::move(r)); });
    s->lose(a, "not to be lost", number(100));
    closed(2);
    const auto r = asked.get_future().get();
    REQUIRE(!r);
    CHECK(error_code(r.error()) == ErrorCode::CLOSED);
    c.net.mute(2, 1, false);
    must(s->send(a, number(3)));
    // It came, and the answer did not.
    c.net.mute(1, 2, true);
    closed(4);
    c.net.mute(1, 2, false);
    must(s->send(a, number(5)));
    REQUIRE(in(5s, [&] { const std::lock_guard guard(c.lock); return c.out.contains(5); }));
    uint64_t refused = 0;
    Told told;
    c.at(0)->inside(0, [&](Shard& x) { must(x.refused([&](const Shard::Refused& r) { refused += r.why == "not to be lost"; return true; })); }, told.then());
    must(told.f.get());
    CHECK(refused == 1);
    s->rest();                                  // nothing is left of them
    std::this_thread::sleep_for(500ms);
    const std::lock_guard guard(c.lock);
    CHECK(c.out.size() == 4);
    CHECK_FALSE(c.out.contains(2));
    for (const auto& [n, at]: c.out) CHECK(at.size() == 1);
}

TEST_CASE("a call while nobody leads", "[shards][copies]")
{
    Cluster c("nobody", 1);
    const auto of = [&](size_t i) {
        auto s = c.settings(i, 1);
        s.others->unknown = 400ms;
        return s;
    };
    for (size_t i = 0; i < 3; i++) must(c.open(i, of(i)));
    const uint64_t a = c.actors(1)[0];
    c.close(0);
    c.close(2);
    const auto s = c.at(1);
    REQUIRE(in(10s, [&] { return s->leader(0) == 0; }));
    s->lose(a, "not to be lost", number(100));              // nobody waits for it, and it waits as long as it takes
    const auto began = std::chrono::steady_clock::now();
    const auto st = s->send(a, number(1));
    REQUIRE(!st);
    CHECK(error_code(st.error()) == ErrorCode::REFUSED);
    CHECK_THAT(message_of(st), ContainsSubstring("has no leader that this server knows of, and nothing was done"));
    CHECK(std::chrono::steady_clock::now() - began >= 400ms);
    // One that waits is done when somebody leads.
    must(c.open(0, of(0)));
    must(c.open(2, of(2)));
    Expected<void> later = make_error(ErrorCode::REFUSED, "not yet");
    CHECK(in(10s, [&] { later = s->send(a, number(2)); return bool(later); }));
    REQUIRE(in(5s, [&] { const std::lock_guard guard(c.lock); return c.out.contains(2); }));
    REQUIRE(c.gather(0, 1));
    uint64_t refused = 0;
    Told told;
    c.at(0)->inside(0, [&](Shard& x) { must(x.refused([&](const Shard::Refused& r) { refused += r.why == "not to be lost"; return true; })); }, told.then());
    must(told.f.get());
    CHECK(refused == 1);
    const std::lock_guard guard(c.lock);
    CHECK_FALSE(c.out.contains(1));
}

TEST_CASE("a server that was silent for too long", "[shards][copies]")
{
    Cluster c("silent", 1);
    const auto open = [&](std::chrono::milliseconds quiet) {
        for (size_t i = 0; i < 3; i++) {
            auto s = c.settings(i, 1);
            s.shard.callers_kept = i == 0 ? 400ms : std::chrono::milliseconds(24h);        // the leader's counts
            s.others->quiet = quiet;
            must(c.open(i, s));
        }
    };
    SECTION("is told that it was forgotten")
    {
        open(1h);
        const uint64_t a = c.actors(1)[0];
        REQUIRE(c.gather(0, 1));
        must(c.at(1)->send(a, number(1)));
        std::this_thread::sleep_for(100ms);
        must(c.at(2)->send(a, number(2)));
        CHECK(callers_of(*c.at(0), 0).size() >= 2);      // one that asks twice for a number may get two
        std::this_thread::sleep_for(500ms);
        must(c.at(0)->send(a, number(3)));      // no turn is made for that alone
        CHECK(callers_of(*c.at(0), 0).empty());
        // What it asks waits for its last call, and is answered though the shard does not know that one.
        Told told;
        c.at(1)->send(a, number(4), told.then());
        std::promise<Expected<actors::Bytes>> asked;
        c.at(1)->ask(a, {}, [&](Expected<actors::Bytes> r) { asked.set_value(std::move(r)); });
        const auto st = told.f.get();
        REQUIRE(!st);
        CHECK(error_code(st.error()) == ErrorCode::CLOSED);
        CHECK_THAT(message_of(st), ContainsSubstring("has forgotten this server's calls"));
        CHECK(count_of(must(asked.get_future().get())) == 3);
        must(c.at(1)->send(a, number(5)));
        REQUIRE(in(5s, [&] { const std::lock_guard guard(c.lock); return c.out.contains(5); }));
        const std::lock_guard guard(c.lock);
        CHECK_FALSE(c.out.contains(4));
    }
    SECTION("takes a new number before that")
    {
        open(100ms);
        const uint64_t a = c.actors(1)[0];
        REQUIRE(c.gather(0, 1));
        size_t most = 0;
        for (uint64_t n = 1; n <= 8; n++) {
            must(c.at(1)->send(a, number(n)));
            std::this_thread::sleep_for(n % 4 ? 200ms : 500ms);
            most = std::max(most, callers_of(*c.at(0), 0).size());
        }
        CHECK(most > 1);
        CHECK(most < 6);
    }
}

// What a server passed on is done in its order when it leads itself, and what is new comes after that.
TEST_CASE("the order of calls when the caller becomes the leader", "[shards][copies]")
{
    Cluster c("order", 1);
    for (size_t i = 0; i < 3; i++) {
        auto s = c.settings(i, 1);
        s.others->unknown = 60s;
        must(c.open(i, s));
    }
    const uint64_t a = c.actors(1)[0];
    for (uint64_t round = 0; round < 6; round++) {
        REQUIRE(c.gather(0, 1));
        const auto s = c.at(1);
        std::vector<Told> told(300);
        uint64_t n = 0;
        const auto send = [&](size_t many) { for (; many; many--, n++) s->send(a, number(round * 1000 + n + 1), told[n].then()); };
        send(50);
        c.net.mute(1, 2, true);
        send(50);
        std::this_thread::sleep_for(20ms);
        if (round % 2) c.net.mute(2, 1, true);
        send(50);
        std::this_thread::sleep_for(20ms);
        c.net.part(1, true, 0);
        c.net.part(3, true, 0);                 // it has no majority yet
        std::this_thread::sleep_for(300ms);
        c.net.part(3, false, 0);
        while (c.leads(0) != 1 && s->leader(0) != 3) if (n < 280) { send(1); std::this_thread::sleep_for(2ms); }
        send(20);
        c.net.mute(2, 1, false);
        c.net.mute(1, 2, false);
        c.net.part(1, false, 0);
        for (uint64_t i = 0; i < n; i++) {
            REQUIRE(told[i].is(20s));
            CHECK(message_of(told[i].f.get()) == "no error");
        }
        REQUIRE(in(10s, [&] { const std::lock_guard guard(c.lock); return c.out.contains(round * 1000 + n); }));
        const std::lock_guard guard(c.lock);
        uint64_t last = 0;
        for (uint64_t i = 1; i <= n; i++) {
            const auto& at = c.out[round * 1000 + i];
            REQUIRE(at.size() == 1);
            REQUIRE(at.begin()->second > last);
            last = at.begin()->second;
        }
    }
}

// Not all go at once.
TEST_CASE("many calls at a server that does not lead", "[shards][copies]")
{
    Cluster c("many", 1);
    for (size_t i = 0; i < 3; i++) {
        auto s = c.settings(i, 1);
        s.others->unknown = 60s;
        s.others->tick = 50ms;                  // large messages take their time
        must(c.open(i, s));
    }
    const uint64_t a = c.actors(1)[0];
    REQUIRE(c.gather(0, 1));
    const auto s = c.at(1);
    must(s->send(a, number(1'000'000)));
    Calls calls;
    std::atomic<uint64_t> done{};
    constexpr uint64_t MANY = 20'000;
    const auto out = [&] { const std::lock_guard guard(c.lock); return c.out.size(); };
    c.net.mute(1, 2, true);
    const size_t notes = c.net.notes;
    for (uint64_t n = 1; n <= MANY; n++) s->send(a, number(n), calls.of<void>([&](Expected<void> st) { done += bool(st); }));
    REQUIRE(in(10s, [&] { return out() >= 4096; }));
    std::this_thread::sleep_for(300ms);
    CHECK(out() == 4097);
    c.net.mute(1, 2, false);
    REQUIRE(in(30s, [&] { return done == MANY; }));
    CHECK(c.net.notes - notes < MANY / 2);      // many in one
    REQUIRE(in(5s, [&] { return out() == MANY + 1; }));
    // Large ones likewise.
    c.net.mute(1, 2, true);
    const auto large = [&](uint64_t n) {
        auto b = number(n);
        b.resize(1 << 20);
        return b;
    };
    for (uint64_t n = 1; n <= 40; n++) s->send(a, large(MANY + n), calls.of<void>([&](Expected<void> st) { done += bool(st); }));
    REQUIRE(in(10s, [&] { return out() >= MANY + 1 + 8; }));
    std::this_thread::sleep_for(300ms);
    REQUIRE(c.leads(0) == 0);                   // another one would answer
    CHECK(out() <= MANY + 1 + 10);
    c.net.mute(1, 2, false);
    REQUIRE(in(30s, [&] { return done == MANY + 40; }));
    const std::lock_guard guard(c.lock);
    uint64_t last = 0;
    for (uint64_t n = 1; n <= MANY + 40; n++) {
        const auto& at = c.out[n];
        REQUIRE(at.size() == 1);
        REQUIRE(at.begin()->second > last);
        last = at.begin()->second;
    }
}

TEST_CASE("messages between shards that different servers lead", "[shards][copies]")
{
    Cluster c("between", 1);
    for (size_t i = 0; i < 3; i++) must(c.open(i, c.settings(i, 2)));
    const auto actors = c.actors(2);
    REQUIRE(c.gather(0, 2));
    REQUIRE(move_away(c, 1) != 0);
    REQUIRE(c.leads(0) == 0);
    Calls calls;
    std::atomic<uint64_t> done{};
    uint64_t n = 0;
    const auto round = [&](size_t from, uint64_t many) {
        for (uint64_t k = 0; k < many; k++) {
            while (calls.open() > 200) std::this_thread::sleep_for(100us);
            c.at(0)->send(actors[from], number(++n, actors[1 - from]), calls.of<void>([&](Expected<void> st) { done += bool(st); }));
        }
    };
    round(0, 1000);
    CHECK(in(10s, [&] { const std::lock_guard guard(c.lock); return c.out.size() == n; }));
    round(1, 1000);
    CHECK(in(10s, [&] { const std::lock_guard guard(c.lock); return c.out.size() == n; }));
    c.net.bad = 5;
    round(0, 1000);
    round(1, 1000);
    CHECK(in(20s, [&] { const std::lock_guard guard(c.lock); return c.out.size() == n; }));
    c.net.bad = 0;
    CHECK(in(10s, [&] { return done == n; }));
    // Those that sent them hear that they are taken.
    for (uint64_t shard = 0; shard < 2; shard++) CHECK(in(10s, [&] {
        const int l = c.leads(shard);
        if (l < 0) return false;
        uint64_t gone = 0;
        Told told;
        c.at(size_t(l))->inside(shard, [&](Shard& x) { gone = x.let_go(); }, told.then());
        if (!told.f.get()) return false;
        if (gone < 2000) (void)c.at(size_t(l))->send(actors[shard], number(1'000'000 + ++n));
        return gone >= 2000;
    }));
    const std::lock_guard guard(c.lock);
    for (uint64_t from = 0; from < 4; from++) {
        uint64_t last = 0;
        for (uint64_t k = from * 1000 + 1; k <= from * 1000 + 1000; k++) {
            REQUIRE(c.out[k].size() == 1);
            REQUIRE(c.out[k].begin()->first == 1 - from % 2);
            REQUIRE(c.out[k].begin()->second > last);
            last = c.out[k].begin()->second;
        }
    }
}

// A leader that the others have replaced does not know it, and says nothing old.
TEST_CASE("what a leader that was replaced is asked", "[shards][copies]")
{
    static std::array<std::atomic<bool>, 3> still;
    Cluster c("old", 1);
    for (size_t i = 0; i < 3; i++) {
        still[i] = false;
        auto s = c.settings(i, 1);
        s.clock = [i] {
            while (still[i]) std::this_thread::sleep_for(100us);
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        };
        must(c.open(i, s));
    }
    const uint64_t a = c.actors(1)[0];
    REQUIRE(c.gather(0, 1));
    must(c.at(0)->send(a, number(1)));
    must(c.at(0)->ask(a, {}));
    std::this_thread::sleep_for(30ms);
    still[0] = true;
    c.net.part(1, true);
    REQUIRE(in(10s, [&] { return c.at(1)->leader(0) > 1 && c.at(size_t(c.at(1)->leader(0)) - 1)->leader(0) == c.at(1)->leader(0); }));
    const size_t next = size_t(c.at(1)->leader(0)) - 1;
    must(c.at(next)->send(a, number(2)));
    CHECK(count_of(must(c.at(next)->ask(a, {}))) == 2);
    CHECK(c.at(0)->leader(0) == 1);             // it stands still, and has heard nothing
    std::promise<Expected<actors::Bytes>> asked;
    c.at(0)->ask(a, {}, [&](Expected<actors::Bytes> r) { asked.set_value(std::move(r)); });
    std::atomic<int> looked{};
    Told look, inside;
    c.at(0)->look(a, [&](Body&) { looked++; }, look.then());
    c.at(0)->inside(0, [&](Shard&) { looked++; }, inside.then());
    std::promise<Expected<Shards::Types>> types;
    c.at(0)->types([&](Expected<Shards::Types> t) { types.set_value(std::move(t)); });
    still[0] = false;
    std::this_thread::sleep_for(50ms);
    c.net.part(1, false);
    CHECK(count_of(must(asked.get_future().get())) == 2);
    CHECK(error_code(look.f.get().error()) == ErrorCode::REFUSED);
    CHECK(error_code(inside.f.get().error()) == ErrorCode::REFUSED);
    CHECK(looked == 0);
    CHECK(must(types.get_future().get()).actors.size() == 1);
}

// Whoever asks sees what the same thread has sent before, also if that was lost and comes later.
TEST_CASE("a question after calls that were lost", "[shards][copies]")
{
    Cluster c("after", 7);
    for (size_t i = 0; i < 3; i++) {
        auto s = c.settings(i, 1);
        s.others->unknown = 60s;
        must(c.open(i, s));
    }
    const uint64_t a = c.actors(1)[0];
    REQUIRE(c.gather(0, 1));
    const auto s = c.at(1);
    c.net.bad = 10;
    Calls calls;
    std::atomic<uint64_t> old{}, answers{};
    uint64_t sent = 0;
    for (int round = 0; round < 300; round++) {
        for (uint64_t k = 0; k <= uint64_t(round) % 3; k++) s->send(a, number(++sent), calls.of<void>([](Expected<void>) {}));
        s->ask(a, {}, calls.of<actors::Bytes>([&, sent](Expected<actors::Bytes> r) {
            answers += bool(r);
            old += r && count_of(*r) < sent;
        }));
        std::this_thread::sleep_for(round % 10 ? 1ms : 20ms);
    }
    c.net.bad = 0;
    REQUIRE(in(10s, [&] { return calls.open() == 0; }));
    CHECK(answers > 200);
    CHECK(old == 0);
    CHECK(calls.twice == 0);
}

// ---- What servers say to each other. The test is one of them, the third, which has nothing to say by itself.

namespace {

using actors::notes::Say;
using actors::notes::What;

std::vector<std::string> lines(const actors::Bytes& note)
{
    std::vector<std::string> all;
    for (PackReader r(note); r.more();) {
        const Say what = Say(r.byte());
        const auto n = [&] { return r.number(); };
        switch (what) {
        case Say::NUMBER: all.push_back(std::format("number {}", n())); break;
        case Say::NUMBERED: { const auto id = n(), caller = n(); all.push_back(std::format("numbered {} {}", id, caller)); break; }
        case Say::CALL: { const auto caller = n(), number = n(); n(); r.text(); all.push_back(std::format("call {} {}", caller, number)); break; }
        case Say::QUESTION: { n(); n(); const auto id = n(); r.text(); all.push_back(std::format("question {}", id)); break; }
        case Say::ANSWER: { const auto caller = n(), number = n(); r.text(); all.push_back(std::format("answer {} {}", caller, number)); break; }
        case Say::ANSWERED: { const auto id = n(); r.text(); all.push_back(std::format("answered {}", id)); break; }
        case Say::FORGOTTEN: all.push_back(std::format("forgotten {}", n())); break;
        case Say::LINK: n(); n(); n(); n(); r.text(); r.text(); all.push_back("link"); break;
        case Say::TAKEN: { n(); for (size_t k = r.count(); k && r.ok; k--) n(); all.push_back("taken"); break; }
        case Say::SERVERS: { std::string l = std::format("servers {}:", n()); for (size_t k = r.count(); k && r.ok; k--) l += std::format(" {}", n()); all.push_back(l); break; }
        case Say::SERVERS_ARE: { const auto id = n(); const bool over = r.byte(); const std::string why(r.text()); all.push_back(std::format("servers are {} {}", id, over ? "over" : "not")); if (!over) all.push_back("waits: " + why); break; }
        }
        if (!r.ok) return {"what cannot be read"};
    }
    return all;
}

struct Third {
    Cluster& c;
    std::mutex lock;
    std::map<std::string, size_t> heard;                    // "FROM: line", what was said to the third server
    std::map<std::string, size_t> passed;                   // likewise, to the others
    std::function<bool(uint64_t from, uint64_t to, const replication::Message&)> goes;      // of messages; under the net's lock
    PackWriter w;

    explicit Third(Cluster& cluster): c(cluster)
    {
        c.net.gate([this](uint64_t from, uint64_t to, const replication::Message* m, const actors::Bytes* note) {
            const std::lock_guard guard(lock);
            if (note) for (const std::string& l: lines(*note)) (to == 3 ? heard : passed)[std::format("{}: {}", from, l)]++;
            return !m || !goes || goes(from, to, *m);
        });
    }
    ~Third() { c.net.gate({}); }

    void only(decltype(goes) f)
    {
        const std::lock_guard guard(lock);
        goes = std::move(f);
    }
    size_t count(const std::string& line)
    {
        const std::lock_guard guard(lock);
        const auto it = heard.find(line);
        return it == heard.end() ? 0 : it->second;
    }
    // The rest of the lines that begin so.
    std::set<std::string> after(const std::string& begin)
    {
        const std::lock_guard guard(lock);
        std::set<std::string> all;
        for (const auto& [l, k]: heard) if (l.starts_with(begin)) all.insert(l.substr(begin.size()));
        return all;
    }
    // Of those to any other server that begin so. One that comes again counts once.
    size_t different(const std::string& begin)
    {
        const std::lock_guard guard(lock);
        std::set<std::string> all;
        for (const auto* const m: {&heard, &passed}) for (const auto& [l, k]: *m) if (l.starts_with(begin)) all.insert(l);
        return all.size();
    }

    Third& wants_number(uint64_t id)
    {
        w.byte(uint8_t(Say::NUMBER));
        w.number(id);
        return *this;
    }
    Third& call(uint64_t caller, uint64_t number, const PackWriter& body)
    {
        w.byte(uint8_t(Say::CALL));
        for (const uint64_t v: {caller, number, number - 1}) w.number(v);
        actors::notes::put(w, body.out);
        return *this;
    }
    Third& question(uint64_t caller, uint64_t after, uint64_t id, const PackWriter& body)
    {
        w.byte(uint8_t(Say::QUESTION));
        for (const uint64_t v: {caller, after, id}) w.number(v);
        actors::notes::put(w, body.out);
        return *this;
    }
    Third& servers(uint64_t id, const std::vector<uint64_t>& all)
    {
        w.byte(uint8_t(Say::SERVERS));
        for (const uint64_t v: {id, uint64_t(all.size())}) w.number(v);
        for (const uint64_t v: all) w.number(v);
        return *this;
    }
    void to(uint64_t server, uint64_t shard = 0) { c.net.say(3, server, shard, std::exchange(w.out, {})); }

    // A number for the calls that follow.
    uint64_t caller(uint64_t server, uint64_t id, uint64_t shard = 0)
    {
        wants_number(id).to(server, shard);
        const std::string begin = std::format("{}: numbered {} ", server, id);
        uint64_t n = 0;
        REQUIRE(in(5s, [&] {
            const std::lock_guard guard(lock);
            for (const auto& [l, k]: heard) if (l.starts_with(begin)) n = std::stoull(l.substr(begin.size()));
            return n != 0;
        }));
        return n;
    }
};

PackWriter body_of(What what, std::initializer_list<uint64_t> numbers = {})
{
    PackWriter w;
    w.byte(uint8_t(what));
    for (const uint64_t n: numbers) w.number(n);
    return w;
}
PackWriter send_of(uint64_t actor, uint64_t attempt)
{
    PackWriter w = body_of(What::SEND, {actor});
    w.byte(0);
    actors::notes::put(w, number(attempt));
    return w;
}
PackWriter ask_of(uint64_t actor)
{
    PackWriter w = body_of(What::ASK, {actor});
    actors::notes::put(w, {});
    return w;
}

}

namespace {

// The thread of a shard that this server leads does nothing while this is there. What is given meanwhile comes to one turn.
struct Hold {
    std::atomic<bool> held{}, go{};
    Told told;
    Hold(Shards& s, uint64_t shard)
    {
        s.inside(shard, [&](Shard&) {
            held = true;
            while (!go) std::this_thread::sleep_for(100us);
        }, told.then());
        while (!held && !told.is()) std::this_thread::sleep_for(100us);
    }
    ~Hold()
    {
        go = true;
        (void)told.f.wait_for(10s);
    }
};

}

TEST_CASE("notes to a leader that come twice or too late", "[shards][copies]")
{
    Cluster c("twice", 1);
    for (size_t i = 0; i < 3; i++) {
        auto s = c.settings(i, 2);
        s.others->unknown = 60s;
        s.others->tick = 50ms;                  // it leads though its thread is held up
        must(c.open(i, s));
    }
    const auto actors = c.actors(2);
    REQUIRE(c.gather(0, 2));
    Third third(c);
    const size_t had = callers_of(*c.at(0), 0).size();
    third.wants_number(7).wants_number(7).to(1);
    const uint64_t me = third.caller(1, 7);
    REQUIRE(callers_of(*c.at(0), 0).size() - had <= 2);     // caller() has asked too, maybe after the turn
    const size_t now = callers_of(*c.at(0), 0).size();
    third.wants_number(8).wants_number(8).wants_number(8).to(1);        // the thread takes them at once
    REQUIRE(in(5s, [&] { return callers_of(*c.at(0), 0).size() > now; }));
    std::this_thread::sleep_for(50ms);
    CHECK(callers_of(*c.at(0), 0).size() == now + 1);

    // Those of a caller that the shard does not know.
    third.call(999'999, 1, send_of(actors[0], 100)).to(1);
    CHECK(in(5s, [&] { return third.count("1: forgotten 999999") == 1; }));
    third.question(999'998, 1, 50, ask_of(actors[0])).to(1);
    CHECK(in(5s, [&] { return third.count("1: forgotten 999998") == 1; }));
    CHECK(third.count("1: answered 50") == 0);

    // What is handed on to another shard is answered when that one has it, however often it is asked.
    c.net.mute(1, 2, true);
    c.net.mute(1, 3, true);
    REQUIRE(move_away(c, 1) > 0);
    PackWriter give = body_of(What::GIVE, {2});
    for (const uint64_t i: {0, 1}) {
        give.number(actors[i]);
        give.text("");
        actors::notes::put(give, number(1 + i));
    }
    const std::string first = std::format("1: answer {} 1", me);
    third.call(me, 1, give).to(1);
    REQUIRE(in(5s, [&] { const std::lock_guard guard(c.lock); return c.out.contains(1); }));
    for (int i = 0; i < 3; i++) {
        third.call(me, 1, give).to(1);
        std::this_thread::sleep_for(20ms);
    }
    CHECK(third.count(first) == 0);
    c.net.mute(1, 2, false);
    c.net.mute(1, 3, false);
    REQUIRE(in(10s, [&] { return third.count(first) > 0; }));
    CHECK(in(5s, [&] { const std::lock_guard guard(c.lock); return c.out.contains(2); }));
    const size_t was = third.count(first);
    third.call(me, 1, give).to(1);
    CHECK(in(5s, [&] { return third.count(first) == was + 1; }));

    // A thread that is held up gets the first ones of much that waits.
    REQUIRE(c.leads(0) == 0);
    c.net.part(3, true);                                        // the second one alone elects no other leader, however long it takes
    std::optional<Hold> hold(std::in_place, *c.at(0), 0);
    PackWriter large = body_of(What::NOTHING);
    large.out.resize(1 << 20);
    for (uint64_t n = 2; n <= 101; n++) third.call(me, n, large).to(1);
    hold.reset();
    const auto answered = [&](uint64_t n) { return third.count(std::format("1: answer {} {}", me, n)) > 0; };
    CHECK(in(5s, [&] { return answered(60); }));
    std::this_thread::sleep_for(100ms);
    CHECK_FALSE(answered(70));
    REQUIRE(c.leads(0) == 0);
    const std::lock_guard guard(c.lock);
    CHECK_FALSE(c.out.contains(100));
}

// What others asked of a leader, and what it had to do itself, when its last turn is not to be.
TEST_CASE("notes to a leader whose turn is lost", "[shards][copies]")
{
    Cluster c("vain", 1);
    const bool known = GENERATE(true, false);
    CAPTURE(known);
    for (size_t i = 0; i < 3; i++) {
        auto s = c.settings(i, 1);
        s.others->unknown = known ? 60'000ms : 300ms;
        must(c.open(i, s));
    }
    const uint64_t a = c.actors(1)[0];
    REQUIRE(c.gather(0, 1));
    Third third(c);
    const uint64_t me = third.caller(1, 7);
    {
        const std::lock_guard guard(c.lock);
        c.keeps = 1;
    }
    must(c.at(0)->send(a, number(1)));
    must(c.at(0)->send(a, number(2)));
    uint64_t one = 0, second = 0;
    REQUIRE(in(5s, [&] {
        const std::lock_guard guard(c.lock);
        if (c.untaken[0].size() < 2) return false;
        one = c.untaken[0].begin()->first;
        second = c.untaken[0].rbegin()->first;
        return true;
    }));
    std::optional<Hold> hold(std::in_place, *c.at(0), 0);
    c.net.part(1, true);
    if (known) c.at(0)->lose(a, "not to be lost", number(100));
    // The last one is told only when the first one is taken too.
    Told own, earlier;
    c.at(0)->taken(0, second, own.then());
    third.wants_number(9).call(me, 1, send_of(a, 3)).question(me, 1, 20, ask_of(a)).question(0, 0, 21, body_of(What::TOOK, {second})).to(1);
    hold.reset();
    REQUIRE(in(10s, [&] { return c.leads(0) > 0 && c.at(0)->leader(0) != 1; }));
    const std::string answer = std::format("1: answer {} 1", me);
    if (!known) {
        std::this_thread::sleep_for(600ms);
        CHECK(third.count(answer) == 0);        // nobody knows
    }
    must(c.at(size_t(c.leads(0)))->send(a, number(4)));
    c.net.part(1, false);
    REQUIRE(in(10s, [&] { return c.at(0)->leader(0) > 1; }));
    std::this_thread::sleep_for(300ms);
    CHECK(third.count(answer) == 0);
    CHECK(third.count("1: answered 20") + third.count("1: answered 21") == 0);
    CHECK(third.different("1: question ") == size_t(known));            // its own one; whoever asked the others asks the next leader
    CHECK(third.different("1: numbered 9 ") == 0);
    REQUIRE(c.gather(0, 1));
    CHECK(third.caller(1, 9) > me);
    third.call(me, 1, send_of(a, 3)).to(1);
    CHECK(in(5s, [&] { return third.count(answer) == 1; }));
    if (known) {
        uint64_t refused = 0;
        Told told;
        c.at(0)->inside(0, [&](Shard& x) { must(x.refused([&](const Shard::Refused& r) { refused += r.why == "not to be lost"; return true; })); }, told.then());
        must(told.f.get());
        CHECK(refused == 1);
        CHECK_FALSE(own.is());
        c.at(0)->taken(0, one, earlier.then());
        REQUIRE(earlier.is(5s));
        must(earlier.f.get());
        REQUIRE(own.is(5s));
        must(own.f.get());
    }
    else REQUIRE(own.is(5s));
    REQUIRE(in(5s, [&] { const std::lock_guard guard(c.lock); return c.out.contains(3); }));
    const std::lock_guard guard(c.lock);
    CHECK(c.out[3].size() == 1);
}

// One that is elected does not lead before the others have its first entry. What comes meanwhile waits for that.
TEST_CASE("notes to a server that was elected and does not lead yet", "[shards][copies]")
{
    Cluster c("elected", 1);
    for (size_t i = 0; i < 3; i++) {
        auto s = c.settings(i, 1);
        s.others->unknown = 60s;
        must(c.open(i, s));
    }
    const uint64_t a = c.actors(1)[0];
    REQUIRE(c.gather(0, 1));
    Third third(c);
    const uint64_t me = third.caller(1, 7);
    {
        const std::lock_guard guard(c.lock);
        c.keeps = 1;
    }
    for (uint64_t n = 1; n <= 3; n++) must(c.at(0)->send(a, number(n)));
    std::vector<uint64_t> out;
    REQUIRE(in(5s, [&] {
        const std::lock_guard guard(c.lock);
        out.clear();
        for (const auto& [n, attempt]: c.untaken[0]) out.push_back(n);
        return out.size() == 3;
    }));
    std::this_thread::sleep_for(100ms);         // all have them
    using Kind = replication::Message::Kind;
    std::atomic<bool> elected{};
    third.only([&](uint64_t from, uint64_t, const replication::Message& m) {
        if (from == 1 || (from == 3 && (m.kind == Kind::PRE_VOTE || m.kind == Kind::VOTE))) return false;
        if (from == 2 && m.kind == Kind::ENTRIES) elected = true;
        return !(from == 2 && m.kind == Kind::ENTRIES && m.count);
    });
    REQUIRE(in(10s, [&] { return elected.load(); }));
    std::this_thread::sleep_for(20ms);
    CHECK(c.at(1)->leader(0) == 0);
    third.call(me, 1, send_of(a, 4)).question(0, 0, 21, body_of(What::TOOK, {out[1]})).to(2);
    std::this_thread::sleep_for(20ms);
    CHECK(third.count(std::format("2: answer {} 1", me)) == 0);
    third.only({});
    CHECK(in(3s, [&] { return third.count(std::format("2: answer {} 1", me)) == 1; }));
    REQUIRE(in(5s, [&] { const std::lock_guard guard(c.lock); return c.handed[1].contains({0, out[2]}); }));
    const std::lock_guard guard(c.lock);
    CHECK(c.handed[1].contains({0, out[0]}));
    CHECK_FALSE(c.handed[1].contains({0, out[1]}));         // it was taken there before
}

// A question that came before a turn needs nothing more than that turn.
TEST_CASE("a question that comes with a call", "[shards][copies]")
{
    Cluster c("with", 1);
    for (size_t i = 0; i < 3; i++) {
        auto s = c.settings(i, 1);
        s.others->tick = 100ms;
        must(c.open(i, s));
    }
    const uint64_t a = c.actors(1)[0];
    REQUIRE(c.gather(0, 1));
    Third third(c);
    const uint64_t me = third.caller(1, 7);
    using Kind = replication::Message::Kind;
    third.only([](uint64_t, uint64_t, const replication::Message& m) { return m.kind != Kind::ENTRIES || m.count; });
    third.call(me, 1, send_of(a, 1)).question(me, 1, 20, ask_of(a)).to(1);
    CHECK(in(300ms, [&] { return third.count("1: answered 20") == 1; }));
    // That one has renewed the lease of the leader, which then needs nobody till the lease ends. The lead lasts longer.
    third.question(me, 1, 19, ask_of(a)).to(1);
    CHECK(in(300ms, [&] { return third.count("1: answered 19") == 1; }));
    std::this_thread::sleep_for(920ms);
    third.question(me, 1, 21, ask_of(a)).to(1);
    std::this_thread::sleep_for(30ms);
    CHECK(third.count("1: answered 21") == 0);  // this one does need more
    third.only({});
    CHECK(in(3s, [&] { return third.count("1: answered 21") == 1; }));
}

// Others go on being answered, and the one that was lost goes again all the same.
TEST_CASE("a question that was lost among many", "[shards][copies]")
{
    Cluster c("among", 1);
    for (size_t i = 0; i < 3; i++) {
        auto s = c.settings(i, 1);
        s.others->unknown = 60s;
        must(c.open(i, s));
    }
    const uint64_t a = c.actors(1)[0];
    REQUIRE(c.gather(0, 1));
    const auto s = c.at(1);
    must(s->ask(a, {}));
    Calls calls;
    std::atomic<bool> told{};
    c.net.mute(2, 1, true);
    s->ask(a, {}, calls.of<actors::Bytes>([&](Expected<actors::Bytes> r) { told = bool(r); }));
    std::this_thread::sleep_for(20ms);
    c.net.mute(2, 1, false);
    int n = 0;
    for (; n < 200 && !told; n++) {
        must(s->ask(a, {}));
        std::this_thread::sleep_for(10ms);
    }
    CHECK(n < 200);
    CHECK(in(5s, [&] { return calls.open() == 0; }));
}

// An answer comes when the process that asked is gone, and the next one waits for another answer.
TEST_CASE("answers for a process before this one", "[shards][copies]")
{
    Cluster c("before", 1);
    for (size_t i = 0; i < 3; i++) {
        auto s = c.settings(i, 1);
        s.others->unknown = 60s;
        must(c.open(i, s));
    }
    REQUIRE(c.gather(0, 1));
    const uint64_t a = c.actors(1)[0];
    must(c.at(0)->send(a, number(1)));
    REQUIRE(c.leads(0) == 0);
    std::mutex lock;
    std::vector<actors::Bytes> old;
    std::atomic<bool> lost{true};
    const Untapped untapped(c.net);
    c.net.gate([&](uint64_t from, uint64_t to, const replication::Message*, const actors::Bytes* note) {
        if (from != 1 || to != 2 || !note || !lost) return true;
        const std::lock_guard guard(lock);
        old.push_back(*note);
        return false;
    });
    const auto some = [&] { const std::lock_guard guard(lock); return old.size(); };
    c.at(1)->ask(a, {}, [](Expected<actors::Bytes>) {});
    REQUIRE(in(5s, [&] { return some() > 0; }));
    const size_t first = some();
    c.at(1)->send(a, number(2), [](Expected<void>) {});     // it asks for a number, and is not told
    REQUIRE(in(5s, [&] { return some() > first; }));
    c.close(1);
    must(c.at(0)->send(a, number(3)));
    const size_t before = some();
    auto s = c.settings(1, 1);
    s.others->unknown = 60s;
    must(c.open(1, s));
    REQUIRE(in(10s, [&] { return c.at(1)->leader(0) == 1; }));
    std::promise<Expected<actors::Bytes>> asked;
    auto f = asked.get_future();
    c.at(1)->ask(a, {}, [&](Expected<actors::Bytes> r) { asked.set_value(std::move(r)); });
    REQUIRE(in(5s, [&] { return some() > before; }));
    for (size_t i = 0; i < before; i++) c.net.say(1, 2, 0, old[i]);
    CHECK(f.wait_for(100ms) != std::future_status::ready);
    lost = false;
    REQUIRE(f.wait_for(5s) == std::future_status::ready);
    CHECK(count_of(must(f.get())) == 2);
    must(c.at(1)->send(a, number(4)));
    c.net.gate({});
}

// What was lost on its way to a leader goes to the next one as soon as that is known, and not after a pause.
TEST_CASE("calls that were lost when another server leads", "[shards][copies]")
{
    using Kind = replication::Message::Kind;
    Cluster c("next", 1);
    for (size_t i = 0; i < 3; i++) {
        auto s = c.settings(i, 1);
        s.others->unknown = 60s;
        s.others->tick = 50ms;
        must(c.open(i, s));
    }
    const uint64_t a = c.actors(1)[0];
    REQUIRE(c.gather(0, 1));
    const auto s = c.at(1);
    must(s->send(a, number(1)));
    std::this_thread::sleep_for(150ms);                     // all have it
    std::atomic<uint64_t> to{};                             // whom the first call since then went to
    std::atomic<uint64_t> only{3}, stuck{}, silent{}, term{}, last{};
    const Untapped untapped(c.net);
    c.net.gate([&](uint64_t from, uint64_t whom, const replication::Message* m, const actors::Bytes* note) {
        if (note) {
            if (from == 2 && std::ranges::any_of(lines(*note), [](const std::string& l) { return l.starts_with("call "); })) to = whom;
            return true;
        }
        if ((m->kind == Kind::PRE_VOTE || m->kind == Kind::VOTE) && from != only) return false;
        if (m->kind == Kind::ENTRIES && from == silent) return false;
        // The leader `stuck` has its first entry with the others, and no more.
        if (m->kind == Kind::ENTRIES && from == stuck && m->count) {
            if (term != m->term) {
                term = m->term;
                last = m->index + m->count;
            }
            return m->index + m->count <= last;
        }
        return true;
    });
    Told first, second;
    c.net.mute(2, 1, true);
    s->send(a, number(2), first.then());
    std::this_thread::sleep_for(20ms);
    CHECK_FALSE(first.is());
    c.net.part(1, true);
    // It may have gone there before `to` was cleared.
    REQUIRE(in(20s, [&] { return s->leader(0) == 3; }));
    CHECK(in(250ms, [&] { return to == 3; }));
    REQUIRE(first.is(5s));
    must(first.f.get());
    c.net.part(1, false);
    REQUIRE(in(20s, [&] { return c.at(0)->leader(0) == 3; }));
    std::this_thread::sleep_for(150ms);
    c.net.mute(2, 1, false);

    // This server leads in between, and its turn is not to be. The leader is then the one before it.
    c.net.mute(2, 3, true);
    s->send(a, number(3), second.then());
    std::this_thread::sleep_for(20ms);
    stuck = 2;
    only = 2;
    silent = 3;                                             // it hears of the next one
    REQUIRE(in(20s, [&] { return s->leader(0) == 2 && c.at(2)->leader(0) == 2; }));
    std::this_thread::sleep_for(150ms);
    CHECK_FALSE(second.is());
    only = 3;
    silent = 0;
    c.net.part(2, true);
    REQUIRE(in(20s, [&] { return s->leader(0) != 2 && c.at(2)->leader(0) == 3; }));
    must(c.at(2)->send(a, number(4)));
    c.net.mute(2, 3, false);
    to = 0;
    c.net.part(2, false);
    REQUIRE(in(20s, [&] { return s->leader(0) == 3; }));
    CHECK(in(250ms, [&] { return to == 3; }));
    REQUIRE(second.is(5s));
    must(second.f.get());
    REQUIRE(in(5s, [&] { const std::lock_guard guard(c.lock); return c.out.size() == 4; }));
    c.net.gate({});
    const std::lock_guard guard(c.lock);
    for (const auto& [n, at]: c.out) CHECK(at.size() == 1);
}

// The thread of a server finds in one go that it leads and that it does not any more. What it had taken in between had no turn, and is not done.
TEST_CASE("a lead that is over before its first turn", "[shards][copies]")
{
    using Kind = replication::Message::Kind;
    Cluster c("short", 1);
    for (size_t i = 0; i < 3; i++) {
        auto s = c.settings(i, 2);
        s.threads = 1;
        s.others->unknown = 60s;
        s.others->tick = 20ms;
        must(c.open(i, s));
    }
    const uint64_t a = c.actors(1)[0];
    const auto s = c.at(1);
    for (uint64_t round = 0; round < 4; round++) {
        const bool has_number = round % 2;                  // the calls are on their way to the leader, or wait for a number
        CAPTURE(round);
        REQUIRE(c.gather(1, 2));                            // the other shard holds the thread up
        while (c.leads(0) != 0) move_away(c, 0);
        REQUIRE(in(10s, [&] { return s->leader(0) == 1; }));
        if (has_number) must(s->send(a, number(10 * round + 1)));
        c.net.mute(2, 1, true);
        Told told[2];
        for (uint64_t k = 0; k < 2; k++) s->send(a, number(10 * round + 2 + k), told[k].then());
        std::this_thread::sleep_for(20ms);

        std::mutex lock;
        uint64_t first = 0;                                 // the new leader's first entry
        std::optional<replication::Message> yes;            // that it is there
        const Untapped untapped(c.net);
        c.net.tap(0, [&](const replication::Message& m) {
            const std::lock_guard guard(lock);
            if (m.from == 3 && (m.kind == Kind::PRE_VOTE || m.kind == Kind::VOTE)) return false;
            if (m.from == 2 && m.kind == Kind::ENTRIES && m.count && !first) first = m.index + m.count;
            if (m.from != 3 || m.to != 2 || m.kind != Kind::ENTRIES_ANSWER) return true;
            if (!m.yes || !first || m.index < first) return true;
            yes = m;
            return false;
        });
        c.net.part(1, true, 0);
        const auto comes = [&] { const std::lock_guard guard(lock); return bool(yes); };
        REQUIRE(in(20s, comes));
        {
            const Hold hold(*s, 1);
            replication::Message m = *yes;
            c.net.say(0, m);
            m.term++;
            m.yes = false;
            c.net.say(0, m);
        }
        c.net.tap(0, {});
        c.net.part(1, false, 0);
        c.net.mute(2, 1, false);
        for (uint64_t k = 0; k < 2; k++) {
            REQUIRE(told[k].is(20s));
            must(told[k].f.get());
        }
        REQUIRE(in(5s, [&] { const std::lock_guard guard(c.lock); return c.out.contains(10 * round + 2) && c.out.contains(10 * round + 3); }));
    }
    const std::lock_guard guard(c.lock);
    for (const auto& [n, at]: c.out) CHECK(at.size() == 1);
}

// ---- Servers that come and go (SC-e2)

namespace {

using Ids = std::vector<uint64_t>;

// A new one, that nobody knows yet.
size_t comes(Cluster& c, size_t shards = 4)
{
    const size_t i = c.n++;
    must(c.open(i, c.settings(i, shards)));
    return i;
}
// All shards of the server have these servers, and nothing is under way.
bool has(Cluster& c, size_t i, const Ids& servers)
{
    return std::ranges::all_of(c.at(i)->stats(), [&](const auto& x) { return x.servers == servers && x.learners.empty() && !x.out && x.useless.empty(); });
}
std::string waits(Cluster& c, uint64_t shard)
{
    const int l = c.leads(shard);
    return l < 0 ? std::string() : c.at(size_t(l))->stats()[shard].waits;
}
// Clients at all servers.
struct Busy {
    Cluster& c;
    std::vector<uint64_t> actors;
    std::atomic<bool> stops{};
    std::atomic<uint64_t> attempts{}, unknown{}, others{};
    std::mutex lock;
    std::set<uint64_t> done, refused;
    std::vector<std::thread> clients;

    Busy(Cluster& c, std::vector<uint64_t> a, size_t many = 4): c(c), actors(std::move(a))
    {
        for (size_t k = 0; k < many; k++) clients.emplace_back([this, k] {
            for (size_t i = k; !stops; i++) {
                const uint64_t a = actors[i % actors.size()], then = i % 5 ? 0 : actors[(i / 5) % actors.size()];
                (void)this->c.call(shard_of(a), [&](Shards& s) {
                    const uint64_t attempt = ++attempts;
                    auto r = s.send(a, number(attempt, then));
                    const std::lock_guard guard(lock);
                    if (r) done.insert(attempt);
                    else if (error_code(r.error()) == ErrorCode::REFUSED) refused.insert(attempt);
                    else if (error_code(r.error()) == ErrorCode::CLOSED) unknown++;
                    else others++;
                    return r;
                }, 30s, k % 2 ? std::optional(i) : std::nullopt);
            }
        });
    }
    size_t so_far() { const std::lock_guard guard(lock); return done.size(); }
    // What was done is there once, and the rest is not.
    void end()
    {
        stops = true;
        for (auto& t: clients) t.join();
        CHECK(in(20s, [&] {
            const std::lock_guard guard(lock), guard_too(c.lock);
            return std::ranges::all_of(done, [&](uint64_t a) { return c.out.contains(a); });
        }));
        CHECK(others == 0);
        CHECK(c.differs == 0);
        CHECK(c.nonsense == 0);
        const std::lock_guard guard(lock), guard_too(c.lock);
        size_t ghosts = 0, twice = 0;
        for (const uint64_t a: refused) ghosts += c.out.contains(a);
        for (const auto& [a, at]: c.out) twice += at.size() != 1;
        CHECK(ghosts == 0);
        CHECK(twice == 0);
    }
    ~Busy() { stops = true; for (auto& t: clients) if (t.joinable()) t.join(); }
};

}

TEST_CASE("servers come and go", "[shards][copies]")
{
    Cluster c("servers", 1);
    c.settled = 100ms;
    for (size_t i = 0; i < 3; i++) must(c.open(i));
    Busy b(c, c.actors(4));
    CHECK(in(10s, [&] { return b.so_far() > 100; }));
    // Two more. They hear of nobody before that.
    for (int i = 0; i < 2; i++) comes(c);
    std::this_thread::sleep_for(300ms);
    for (const auto& x: c.at(3)->stats()) {
        CHECK(x.servers.empty());
        CHECK_FALSE(x.out);
        CHECK(x.useless == Shard::NEW);
        CHECK(x.failed == 0);
        CHECK(x.why == "");
    }
    CHECK(c.at(3)->leader(0) == 0);
    must(c.at(1)->set_servers({5, 4, 3, 2, 1}));
    CHECK(in(10s, [&] { for (size_t i = 0; i < 5; i++) if (!has(c, i, {1, 2, 3, 4, 5})) return false; return true; }));
    for (size_t i = 3; i < 5; i++) for (const auto& x: c.at(i)->stats()) CHECK(x.replaced == 1);
    // They have shards to lead.
    CHECK(in(20s, [&] { for (uint64_t s = 0; s < 4; s++) if (c.leads(s) != int(s)) return false; return true; }));

    // The first two go, and one of them is asked for that. What waits there goes on.
    must(c.at(0)->set_servers({3, 4, 5}));
    for (size_t i = 2; i < 5; i++) CHECK(has(c, i, {3, 4, 5}));
    CHECK(in(10s, [&] { for (size_t i = 0; i < 2; i++) for (const auto& x: c.at(i)->stats()) if (!x.out) return false; return true; }));
    for (uint64_t s = 0; s < 4; s++) CHECK(in(10s, [&] { return c.leads(s) >= 2; }));
    // Whoever is asked there now is told at once.
    CHECK(in(10s, [&] { return c.at(0)->leader(0) == 0; }));
    const auto began = std::chrono::steady_clock::now();
    const uint64_t a = b.actors[0];
    const auto r = c.at(0)->send(a, number(++b.attempts));
    CHECK(error_code(r.error()) == ErrorCode::REFUSED);
    CHECK_THAT(message_of(r), ContainsSubstring("the server 1 is not one of those that have the shard 0 any more"));
    CHECK(std::chrono::steady_clock::now() - began < 500ms);
    c.at(0)->lose(a, "a test", {});                             // nobody waits for this one
    for (size_t i = 0; i < 2; i++) {
        c.close(i, true);
        fs::remove_all(c.dir(i));
    }
    const size_t before = b.so_far();
    CHECK(in(10s, [&] { return b.so_far() > before + 100; }));
    CHECK(in(20s, [&] { for (uint64_t s = 0; s < 4; s++) if (c.leads(s) != int(2 + s % 3)) return false; return true; }));
    // Asked again it is so already.
    must(c.at(4)->set_servers({3, 4, 5}));
    b.end();
}

// It is gone with its disk. Another one takes its place, though it does not answer.
TEST_CASE("another server for one that is lost", "[shards][copies]")
{
    Cluster c("lost", 1);
    for (size_t i = 0; i < 3; i++) must(c.open(i));
    Busy b(c, c.actors(4));
    CHECK(in(10s, [&] { return b.so_far() > 100; }));
    c.close(0);
    fs::remove_all(c.dir(0));
    comes(c);
    must(c.at(3)->leader(0) ? make_error(ErrorCode::CONFLICT, "it knows a leader") : Expected<void>());
    must(c.at(1)->set_servers({2, 3, 4}));
    for (size_t i = 1; i < 4; i++) CHECK(in(10s, [&] { return has(c, i, {2, 3, 4}); }));
    // Now any one of these may be lost.
    c.close(1);
    const size_t before = b.so_far();
    CHECK(in(20s, [&] { return b.so_far() > before + 100; }));
    b.end();
}

TEST_CASE("one server becomes three, and one again", "[shards][copies]")
{
    Cluster c("one", 1);
    c.first = c.n = 1;
    must(c.open(0));
    CHECK(c.at(0)->leader(0) == 1);
    Busy b(c, c.actors(4));
    CHECK(in(10s, [&] { return b.so_far() > 100; }));
    comes(c);
    comes(c);
    must(c.at(0)->set_servers({1, 2, 3}));
    for (size_t i = 0; i < 3; i++) CHECK(in(10s, [&] { return has(c, i, {1, 2, 3}); }));
    c.close(0);
    size_t before = b.so_far();
    CHECK(in(20s, [&] { return b.so_far() > before + 100; }));
    must(c.open(0));
    must(c.at(1)->set_servers({2}));
    CHECK(has(c, 1, {2}));
    c.close(0);
    c.close(2);
    before = b.so_far();
    CHECK(in(10s, [&] { return b.so_far() > before + 100; }));
    c.close(1);
    must(c.open(1));
    CHECK(c.at(1)->leader(3) == 2);
    before = b.so_far();
    CHECK(in(10s, [&] { return b.so_far() > before + 100; }));
    b.end();
}

TEST_CASE("which servers there can be", "[shards][copies]")
{
    Cluster c("which", 1);
    must(c.open(0));
    for (const Ids& bad: std::vector<Ids>{{}, {0, 1}, {1, 2, 1}}) CHECK_THAT(message_of(c.at(0)->set_servers(bad)), ContainsSubstring("need a number each, from 1 on"));
    // Nobody leads.
    auto st = c.at(0)->set_servers({1});
    CHECK(error_code(st.error()) == ErrorCode::REFUSED);
    CHECK_THAT(message_of(st), ContainsSubstring("has no leader that this server knows of, and nothing was done"));
    c.close(0);
    auto s = c.settings(1);
    s.others.reset();
    must(c.open(1, s));
    CHECK_THAT(message_of(c.at(1)->set_servers({1, 2})), ContainsSubstring("have no logs"));
    // Others::joins is for a new directory. One that is there knows better.
    c.close(1);
    s = c.settings(0);
    s.others->joins = true;
    must(c.open(0, s));
    CHECK(has(c, 0, {1, 2, 3}));
}

// The later one counts, whoever asks, and also if the answer to the first one is lost.
TEST_CASE("two lists of servers", "[shards][copies]")
{
    Cluster c("lists", 1);
    for (size_t i = 0; i < 3; i++) must(c.open(i));
    const auto all = c.actors(4);
    REQUIRE(c.gather(0, 4));
    // Nobody will ever hear of a server 9.
    Told one, two, three;
    c.at(1)->set_servers({1, 2, 3, 9}, one.then());
    CHECK(in(10s, [&] { return std::ranges::all_of(c.at(0)->stats(), [](const auto& x) { return x.learners == Ids{9}; }); }));
    CHECK(in(5s, [&] { return waits(c, 0).contains("server 9 does not answer"); }));
    CHECK_FALSE(one.is(1500ms));                                // longer than Others::unknown: the leader says that it goes on
    // The shards go on meanwhile.
    must(c.call(0, [&](Shards& s) { return s.send(all[0], number(1)); }));
    // Whoever waits till a directory has nothing to do waits for this too.
    auto rests = std::async(std::launch::async, [s = c.at(1)] { s->rest(); });
    CHECK(rests.wait_for(200ms) == std::future_status::timeout);
    // The server that asked is not told that it is over.
    c.net.mute(1, 2, true);
    c.at(2)->set_servers({1, 2, 3}, two.then());
    REQUIRE(two.is(10s));
    must(two.f.get());
    CHECK(has(c, 0, {1, 2, 3}));
    CHECK_FALSE(one.is());
    c.net.mute(1, 2, false);
    REQUIRE(one.is(5s));
    const auto st = one.f.get();
    CHECK(error_code(st.error()) == ErrorCode::CONFLICT);
    CHECK_THAT(message_of(st), ContainsSubstring("another list of servers for the shard") && ContainsSubstring("came after this one"));
    CHECK(rests.wait_for(5s) == std::future_status::ready);
    std::this_thread::sleep_for(300ms);
    CHECK(has(c, 0, {1, 2, 3}));
    CHECK(waits(c, 0) == "");
    // Two at the same server, that leads.
    Told four;
    c.at(0)->set_servers({1, 2, 3, 9}, three.then());
    CHECK(in(10s, [&] { return std::ranges::all_of(c.at(0)->stats(), [](const auto& x) { return x.learners == Ids{9}; }); }));
    c.at(0)->set_servers({1, 2, 3}, four.then());
    REQUIRE(four.is(10s));
    must(four.f.get());
    REQUIRE(three.is(5s));
    CHECK(error_code(three.f.get().error()) == ErrorCode::CONFLICT);
    // The same list asked for twice is one.
    comes(c);
    Told five, six;
    c.at(0)->set_servers({1, 2, 3, 4}, five.then());
    c.at(1)->set_servers({4, 3, 2, 1}, six.then());
    REQUIRE(five.is(10s));
    REQUIRE(six.is(10s));
    must(five.f.get());
    must(six.f.get());
}

// It goes on with another leader, and if whoever asked is gone, with whoever asks next.
TEST_CASE("other servers while leaders are lost", "[shards][copies]")
{
    Cluster c("leaders", 1);
    for (size_t i = 0; i < 3; i++) must(c.open(i));
    Busy b(c, c.actors(4), 2);
    REQUIRE(c.gather(0, 4));
    comes(c);
    comes(c);
    c.net.part(4, true);                                        // the learner is not there yet
    Told one;
    c.at(1)->set_servers({2, 3, 4, 5}, one.then());
    CHECK(in(10s, [&] { return std::ranges::all_of(c.at(0)->stats(), [](const auto& x) { return x.servers == Ids{1, 2, 3, 5}; }); }));
    CHECK_THAT(waits(c, 0), ContainsSubstring("server 4 does not answer"));
    c.close(0);
    CHECK(in(20s, [&] { return c.leads(0) > 0 && waits(c, 0).contains("server 4"); }));
    CHECK_FALSE(one.is());
    // Whoever asked is gone. Its answer says that nobody knows.
    c.close(1);
    REQUIRE(one.is(5s));
    CHECK(error_code(one.f.get().error()) == ErrorCode::CLOSED);
    must(c.open(1));
    c.net.part(4, false);
    must(c.open(0));                                            // four of five have to answer, for the last but one to go
    must(c.call(0, [](Shards& s) { return s.set_servers({2, 3, 4, 5}); }));
    for (size_t i = 1; i < 5; i++) CHECK(in(10s, [&] { return has(c, i, {2, 3, 4, 5}); }));
    b.end();
}

TEST_CASE("a list of servers that nobody answers for any more", "[shards][copies]")
{
    Cluster c("silent", 1);
    for (size_t i = 0; i < 3; i++) must(c.open(i));
    (void)c.actors(4);
    REQUIRE(c.gather(0, 4));
    Told one;
    c.at(1)->set_servers({1, 2, 3, 9}, one.then());
    CHECK(in(10s, [&] { return std::ranges::all_of(c.at(0)->stats(), [](const auto& x) { return x.learners == Ids{9}; }); }));
    CHECK_FALSE(one.is(500ms));
    c.net.part(2, true);
    const auto began = std::chrono::steady_clock::now();
    REQUIRE(one.is(5s));
    CHECK(std::chrono::steady_clock::now() - began > 500ms);
    const auto st = one.f.get();
    CHECK(error_code(st.error()) == ErrorCode::CLOSED);
    CHECK_THAT(message_of(st), ContainsSubstring("nobody has answered for the shard") && ContainsSubstring("it waited for this: server 9 does not answer"));
    // The leader goes on with it.
    CHECK_THAT(waits(c, 0), ContainsSubstring("server 9"));
    c.net.part(2, false);
}

// Whoever answers stays till the last, so that there is always a majority: three and one of them dead become one.
TEST_CASE("servers that do not answer go first", "[shards][copies]")
{
    Cluster c("dead", 1);
    c.first = c.n = 5;
    for (size_t i = 0; i < 5; i++) must(c.open(i));
    const auto all = c.actors(4);
    REQUIRE(c.gather(1, 4));
    c.close(3);
    c.close(4);
    std::this_thread::sleep_for(100ms);
    must(c.at(2)->set_servers({2}));
    CHECK(has(c, 1, {2}));
    c.close(0);
    c.close(2);
    must(c.at(1)->send(all[0], number(1)));

    // The one that is left could not confirm anything with a dead one: it waits.
    comes(c);
    must(c.at(1)->set_servers({2, 6}));
    c.close(5);
    CHECK(in(5s, [&] { for (uint64_t s = 0; s < 4; s++) if (c.leads(s) >= 0) return false; return true; }));
    CHECK(error_code(c.at(1)->set_servers({2}).error()) == ErrorCode::REFUSED);
    must(c.open(5));
    REQUIRE(in(10s, [&] { for (uint64_t s = 0; s < 4; s++) if (c.leads(s) < 0) return false; return true; }));
    must(c.at(5)->set_servers({2}));
    CHECK(has(c, 1, {2}));
}

// The dead ones have the lowest numbers.
TEST_CASE("the first servers do not answer, and go first", "[shards][copies]")
{
    Cluster c("first", 1);
    c.first = c.n = 5;
    for (size_t i = 0; i < 5; i++) must(c.open(i, c.settings(i, 1)));
    REQUIRE(c.gather(3, 1));
    c.close(0);
    c.close(1);
    std::this_thread::sleep_for(100ms);
    must(c.at(2)->set_servers({4}));
    CHECK(has(c, 3, {4}));
}

namespace {

// Who was told to lead, while it is there.
struct Heirs {
    Cluster& c;
    std::mutex lock;
    std::vector<uint64_t> told;
    std::atomic<bool> lost{};
    explicit Heirs(Cluster& cluster): c(cluster)
    {
        c.net.gate([this](uint64_t, uint64_t to, const replication::Message* m, const actors::Bytes*) {
            if (!m || m->kind != replication::Message::Kind::LEAD_NOW) return true;
            const std::lock_guard guard(lock);
            if (told.empty() || told.back() != to) told.push_back(to);
            return !lost;
        });
    }
    ~Heirs() { c.net.gate({}); }
    std::vector<uint64_t> all() { const std::lock_guard guard(lock); return told; }
};

}

// A leader that is not to stay hands over to one that is, and so does one that stops while a list is in work, if it can.
TEST_CASE("who leads after a server that is not on the list", "[shards][copies]")
{
    Cluster c("heirs", 1);
    for (size_t i = 0; i < 3; i++) {
        auto s = c.settings(i, 1);
        s.others->tick = 50ms;                                  // so that all answer in time on a machine that is busy
        must(c.open(i, s));
    }
    REQUIRE(c.gather(0, 1));
    Heirs heirs(c);
    SECTION("it goes")
    {
        must(c.at(1)->set_servers({3}));
        CHECK(heirs.all() == Ids{3});
        CHECK(handed(c, 0, 0) == 1);
        CHECK(has(c, 2, {3}));
    }
    SECTION("it stops, and one that is to stay is there")
    {
        Told one;
        c.at(1)->set_servers({3, 9}, one.then());
        REQUIRE(in(10s, [&] { return waits(c, 0).contains("server 9 does not answer"); }));
        std::this_thread::sleep_for(300ms);                     // the third one was cut off when the first one was elected, and has answered since
        CHECK(heirs.all().empty());                             // not before all the others are there
        c.close(0, true);
        CHECK(heirs.all() == Ids{3});
    }
    SECTION("it stops, and none is there")
    {
        Told one;
        c.at(0)->set_servers({1, 9}, one.then());
        REQUIRE(in(10s, [&] { return waits(c, 0).contains("server 9 does not answer"); }));
        c.close(0, true);
        CHECK(heirs.all().size() == 1);
        REQUIRE(one.is(5s));
        CHECK(error_code(one.f.get().error()) == ErrorCode::CLOSED);
    }
}

// The shard takes nothing while it is handed over. So a server that does not come to lead is told only now and then.
TEST_CASE("the server that is to lead for one that goes does not", "[shards][copies]")
{
    Cluster c("noheir", 1);
    for (size_t i = 0; i < 3; i++) must(c.open(i, c.settings(i, 1)));
    const uint64_t a = c.actors(1)[0];
    REQUIRE(c.gather(0, 1));
    Heirs heirs(c);
    heirs.lost = true;
    Told one;
    c.at(1)->set_servers({2, 3}, one.then());
    REQUIRE(in(10s, [&] { return !heirs.all().empty(); }));
    uint64_t n = 0;
    for (const auto till = std::chrono::steady_clock::now() + 1500ms; std::chrono::steady_clock::now() < till; std::this_thread::sleep_for(1ms)) must(c.at(0)->send(a, number(++n)));
    CHECK(n > 200);
    CHECK(handed(c, 0, 0) >= 2);                                // at 0, 300, 900 and 2100 ms
    CHECK(handed(c, 0, 0) <= 4);
    CHECK_THAT(waits(c, 0), ContainsSubstring("is to lead, and to remove the server 1"));
    CHECK_FALSE(one.is());
    heirs.lost = false;
    REQUIRE(one.is(10s));
    must(one.f.get());
    CHECK(in(5s, [&] { return has(c, 1, {2, 3}) && has(c, 2, {2, 3}); }));
}

// The server that should lead a shard by its number waits till the list is done.
TEST_CASE("a shard stays where it is while it gets other servers", "[shards][copies]")
{
    Cluster c("stays", 1);
    c.settled = 50ms;
    for (size_t i = 0; i < 3; i++) must(c.open(i, c.settings(i, 1)));
    REQUIRE(in(20s, [&] { return c.leads(0) == 0; }));
    const uint64_t had = handed(c, 1, 0) + handed(c, 2, 0);
    Told one, two;
    c.at(1)->set_servers({1, 2, 3, 9}, one.then());
    REQUIRE(in(10s, [&] { return waits(c, 0).contains("server 9"); }));
    c.net.part(1, true);
    REQUIRE(in(20s, [&] { return c.leads(0) > 0 && c.at(0)->leader(0) == 0; }));
    c.net.part(1, false);
    REQUIRE(in(10s, [&] { return c.at(0)->leader(0) > 1 && waits(c, 0).contains("server 9"); }));
    std::this_thread::sleep_for(600ms);
    CHECK(c.leads(0) > 0);
    CHECK(handed(c, 1, 0) + handed(c, 2, 0) == had);
    c.at(2)->set_servers({1, 2, 3}, two.then());
    REQUIRE(two.is(10s));
    must(two.f.get());
    CHECK(in(20s, [&] { return c.leads(0) == 0; }));
}

// The leader asked itself, and then it leads no more and hears of nobody who does.
TEST_CASE("a leader that was asked for other servers and is cut off", "[shards][copies]")
{
    Cluster c("alone", 1);
    for (size_t i = 0; i < 3; i++) must(c.open(i, c.settings(i, 1)));
    REQUIRE(c.gather(0, 1));
    Told one;
    c.at(0)->set_servers({1, 2, 3, 9}, one.then());
    REQUIRE(in(10s, [&] { return waits(c, 0).contains("server 9"); }));
    c.net.part(1, true);
    REQUIRE(one.is(5s));
    const auto st = one.f.get();
    CHECK(error_code(st.error()) == ErrorCode::CLOSED);
    CHECK_THAT(message_of(st), ContainsSubstring("nobody has answered for the shard 0"));
    CHECK(c.at(0)->leader(0) == 0);
}

// The leader still tells it of the entry with its removal, and until it hears nothing more its calls go there.
TEST_CASE("a call at a server that has just gone", "[shards][copies]")
{
    Cluster c("gone", 1);
    for (size_t i = 0; i < 3; i++) {
        auto s = c.settings(i, 1);
        s.others->tick = 100ms;
        must(c.open(i, s));
    }
    REQUIRE(c.gather(2, 1));
    const uint64_t a = must(c.at(2)->make("echo@1"));           // the first one has never called, and needs a number for that
    must(c.at(0)->set_servers({2, 3}));
    REQUIRE(in(500ms, [&] { return c.at(0)->stats()[0].out; }));
    CHECK(c.at(0)->leader(0) == 3);                             // for a second at least
    Told one;
    {
        const Hold hold(*c.at(2), 0);                           // for some of the first one's ticks
        c.at(0)->send(a, number(1), one.then());
        CHECK_FALSE(one.is(300ms));
    }
    REQUIRE(one.is(5s));
    must(one.f.get());
    CHECK(in(5s, [&] { return c.at(0)->leader(0) == 0; }));
    CHECK(error_code(c.at(0)->send(a, number(2)).error()) == ErrorCode::REFUSED);
}

// It is out, and the note that says so is lost.
TEST_CASE("a server that asked to go hears that it is over", "[shards][copies]")
{
    Cluster c("hears", 1);
    for (size_t i = 0; i < 3; i++) must(c.open(i, c.settings(i, 1)));
    REQUIRE(c.gather(2, 1));
    std::atomic<int> lost{};
    const Untapped untapped(c.net);
    c.net.gate([&](uint64_t from, uint64_t to, const replication::Message*, const actors::Bytes* note) {
        if (!note || from != 3 || to != 1) return true;
        for (const auto& l: lines(*note)) if (l.starts_with("servers are") && l.ends_with("over")) return ++lost > 2;
        return true;
    });
    must(c.at(0)->set_servers({2, 3}));
    CHECK(lost == 3);
    CHECK(c.at(0)->leader(0) == 0);
    CHECK(has(c, 2, {2, 3}));
    c.net.gate({});
}

TEST_CASE("how often a leader is asked for other servers", "[shards][copies]")
{
    using Clock = std::chrono::steady_clock;
    Cluster c("often", 1);
    for (size_t i = 0; i < 3; i++) {
        auto s = c.settings(i, 1);
        s.others->tick = 50ms;
        s.others->unknown = 60s;
        must(c.open(i, s));
    }
    REQUIRE(c.gather(0, 1));
    // The third one is never the leader.
    c.net.tap(0, [](const replication::Message& m) { return m.from != 3 || (m.kind != replication::Message::Kind::PRE_VOTE && m.kind != replication::Message::Kind::VOTE); });
    std::mutex lock;
    std::map<uint64_t, std::vector<Clock::time_point>> asked;   // whom
    const Untapped untapped(c.net);
    c.net.gate([&](uint64_t from, uint64_t to, const replication::Message*, const actors::Bytes* note) {
        if (note && from == 3) for (const auto& l: lines(*note)) if (l.starts_with("servers ") && !l.starts_with("servers are")) {
            const std::lock_guard guard(lock);
            asked[to].push_back(Clock::now());
        }
        return true;
    });
    Told one;
    c.at(2)->set_servers({1, 2, 3, 9}, one.then());
    std::this_thread::sleep_for(3s);
    {
        const std::lock_guard guard(lock);
        CHECK(asked[1].size() >= 4);                            // each 500 ms
        CHECK(asked[1].size() <= 8);
        CHECK(asked.size() == 1);
    }
    // A new leader at once.
    for (int round = 0; round < 4; round++) {
        std::this_thread::sleep_for(300ms);                     // the next one gets all entries that the third one has, or that one would not vote for it
        const int was = c.leads(0);
        REQUIRE(was >= 0);
        const uint64_t next = uint64_t(1 - was) + 1;
        {
            const std::lock_guard guard(lock);
            asked.clear();
        }
        c.net.part(uint64_t(was) + 1, true);
        REQUIRE(in(20s, [&] { return c.at(2)->leader(0) == next; }));
        const auto since = Clock::now();
        REQUIRE(in(5s, [&] { const std::lock_guard guard(lock); return asked.contains(next); }));
        c.net.part(uint64_t(was) + 1, false);
        const std::lock_guard guard(lock);
        CHECK(asked[next].front() - since < 100ms);
        REQUIRE(in(5s, [&] { return c.at(size_t(was))->leader(0) == next && c.leads(0) == int(next) - 1; }));
    }
    c.net.tap(0, {});
    c.net.gate({});
}

TEST_CASE("notes about other servers that come twice or too late", "[shards][copies]")
{
    Cluster c("lists2", 1);
    for (size_t i = 0; i < 3; i++) {
        auto s = c.settings(i, 1);
        s.others->unknown = 300ms;
        s.others->tick = 50ms;                                  // it leads though its thread is held up
        must(c.open(i, s));
    }
    REQUIRE(c.gather(0, 1));
    Third third(c);
    const Ids more{1, 2, 3, 9}, few{1, 2, 3};
    const auto learners = [&](size_t i) { return c.at(i)->stats()[0].learners; };
    // Only the leader answers.
    third.servers(6, more).to(2);
    std::this_thread::sleep_for(100ms);
    CHECK(third.count("2: servers are 6 not") + third.count("2: servers are 6 over") == 0);
    CHECK(learners(0).empty());
    // Two that ask for the same are told at once when it is over.
    third.servers(7, more).servers(8, more).to(1);
    REQUIRE(in(5s, [&] { return learners(0) == Ids{9}; }));
    CHECK(third.count("1: servers are 7 not") == 1);
    CHECK(third.count("1: servers are 8 not") == 1);
    must(c.at(0)->set_servers(few));
    CHECK(in(5s, [&] { return third.count("1: servers are 7 over") == 1 && third.count("1: servers are 8 over") == 1; }));
    // Whoever did not hear that asks again, and again.
    for (size_t k = 2; k < 12; k++) {
        std::this_thread::sleep_for(100ms);
        third.servers(7, more).to(1);
        CHECK(in(5s, [&] { return third.count("1: servers are 7 over") == k; }));
    }
    CHECK(learners(0).empty());
    CHECK(third.count("1: servers are 7 not") == 1);
    // It is not remembered for ever.
    std::this_thread::sleep_for(800ms);
    third.servers(7, more).to(1);
    CHECK(in(5s, [&] { return third.count("1: servers are 7 not") == 2 && learners(0) == Ids{9}; }));

    // The list of a lead that is over does not come back into force.
    c.net.part(1, true);
    REQUIRE(in(20s, [&] { return c.leads(0) > 0 && c.at(0)->leader(0) == 0; }));
    must(c.call(0, [&](Shards& s) { return &s == c.at(0).get() ? make_error(ErrorCode::REFUSED, "not this one") : s.set_servers(few); }));
    c.net.part(1, false);
    REQUIRE(c.gather(0, 1));
    REQUIRE(in(5s, [&] { return has(c, 0, few); }));
    std::this_thread::sleep_for(200ms);
    CHECK(has(c, 0, few));
}

// It is over when the last change is confirmed, and not when it is made.
TEST_CASE("a change of the servers that is not confirmed", "[shards][copies]")
{
    Cluster c("change", 1);
    for (size_t i = 0; i < 3; i++) must(c.open(i, c.settings(i, 1)));
    const uint64_t a = c.actors(1)[0];
    REQUIRE(c.gather(0, 1));
    std::atomic<bool> lost{true};
    const Untapped untapped(c.net);
    c.net.tap(0, [&](const replication::Message& m) { return !(lost && m.from == 1 && m.kind == replication::Message::Kind::ENTRIES && m.count); });
    Told one;
    c.at(0)->set_servers({1, 2}, one.then());
    CHECK(in(5s, [&] { return waits(c, 0) == "the server 3 goes, and that is not confirmed"; }));
    for (int k = 0; k < 20; k++) {
        std::this_thread::sleep_for(10ms);
        CHECK(waits(c, 0) == "the server 3 goes, and that is not confirmed");
    }
    CHECK_FALSE(one.is());
    lost = false;
    REQUIRE(one.is(10s));
    must(one.f.get());
    c.net.tap(0, {});
    // With turns under way it says all the same what it waits for.
    Busy b(c, {a});
    Third third(c);
    Told two;
    c.at(0)->set_servers({1, 2, 9}, two.then());
    REQUIRE(in(10s, [&] { return waits(c, 0).contains("server 9 does not answer"); }));
    for (int k = 0; k < 300; k++) {
        third.servers(7, {1, 2, 9}).to(1);
        std::this_thread::sleep_for(1ms);
    }
    b.end();
    CHECK(third.after("1: waits: ").size() > 0);
    for (const std::string& w: third.after("1: waits: ")) CHECK_THAT(w, ContainsSubstring("server 9"));
}

// The disk is full when the leader writes the change down. A call that comes at that time is not told of it.
TEST_CASE("a change of the servers that cannot be written", "[shards][copies]")
{
    const int more = GENERATE(0, 1);                            // the clock is read twice in a round
    CAPTURE(more);
    static std::atomic<bool> steps;
    static std::atomic<int> tokens;
    steps = false;
    tokens = 0;
    const Full disk;
    Cluster c("full", 1);
    for (size_t i = 0; i < 3; i++) {
        auto s = c.settings(i, 1);
        s.others->tick = 50ms;
        s.clock = [i] {
            while (i == 0 && steps) {
                int n = tokens;
                if (n > 0 && tokens.compare_exchange_strong(n, n - 1)) break;
                std::this_thread::sleep_for(50us);
            }
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        };
        must(c.open(i, s));
    }
    const uint64_t a = c.actors(1)[0];
    REQUIRE(c.gather(0, 1));
    must(c.at(0)->send(a, number(1)));
    const auto step = [&](int n) {
        tokens += n;
        REQUIRE(in(5s, [&] { return tokens == 0; }));
        std::this_thread::sleep_for(2ms);
    };
    std::this_thread::sleep_for(5ms);
    steps = true;
    std::this_thread::sleep_for(60ms);                          // it stands there
    Told one, two;
    c.at(0)->set_servers({1, 2, 3, 9}, one.then());
    step(2 + more);
    disk.at(0);
    c.at(0)->send(a, number(2), two.then());
    step(2);
    steps = false;
    const bool failed = in(5s, [&] { return c.at(0)->stats()[0].failed > 0; });
    disk.room();
    CHECK(failed);
    REQUIRE(two.is(10s));
    const auto st = two.f.get();
    CAPTURE(message_of(st));
    CHECK((st || error_code(st.error()) == ErrorCode::REFUSED || error_code(st.error()) == ErrorCode::CLOSED));
    // The list is not forgotten.
    CHECK(in(10s, [&] { return waits(c, 0).contains("server 9"); }));
    must(c.at(1)->set_servers({1, 2, 3}));
}

// The state comes late, and the new server is opened again meanwhile. The leader does not change.
TEST_CASE("a new server that is opened again before it has a state", "[shards][copies]")
{
    Cluster c("again", 1);
    for (size_t i = 0; i < 3; i++) must(c.open(i));
    const auto all = c.actors(4);
    REQUIRE(c.gather(2, 4));
    for (uint64_t k = 1; k <= 20; k++) must(c.at(2)->send(all[k % 4], number(k)));
    const size_t i = comes(c);
    std::atomic<bool> lost{true};
    std::atomic<size_t> entries{};
    const Untapped untapped(c.net);
    c.net.gate([&](uint64_t, uint64_t to, const replication::Message* m, const actors::Bytes*) {
        if (!m || to != 4) return true;
        if (m->kind == replication::Message::Kind::ENTRIES && m->count && m->index < 5) entries++;
        return m->kind != replication::Message::Kind::PIECE || !lost;
    });
    Told one;
    c.at(0)->set_servers({1, 2, 3, 4}, one.then());
    CHECK(in(10s, [&] { return std::ranges::all_of(c.at(i)->stats(), [](const auto& x) { return !x.servers.empty() || x.useless == Shard::NEW; }) && c.at(i)->leader(0) == 3; }));
    c.close(i);
    must(c.open(i));
    for (const auto& x: c.at(i)->stats()) CHECK(x.useless == Shard::NEW);
    // A call there goes to the leader.
    CHECK(in(10s, [&] { return c.at(i)->leader(0) == 3; }));
    must(c.at(i)->send(all[0], number(21)));
    CHECK_FALSE(one.is());
    lost = false;
    REQUIRE(one.is(20s));
    must(one.f.get());
    CHECK(has(c, i, {1, 2, 3, 4}));
    for (const auto& x: c.at(i)->stats()) CHECK(x.replaced == 1);
    // That a new one had no state is no reason to be careful with it: found to differ once it gets another state at once.
    CHECK(c.at(i)->stats()[0].failed == 0);
    c.servers[i].other = true;
    const auto differs = [&] { must(c.at(2)->send(all[0], number(100))); return c.at(i)->stats()[0].failed == 1; };
    CHECK(in(10s, differs));
    c.servers[i].other = false;
    CHECK(in(10s, [&] { const auto x = c.at(i)->stats()[0]; return x.replaced == 2 && x.useless.empty(); }));
    c.net.gate({});
}

// Whatever becomes of the servers meanwhile, and whichever of them is asked for which others.
TEST_CASE("servers come and go while others are lost", "[shards][copies]")
{
    const char* const given = std::getenv("MEMORIA_TEST_SEED");
    const uint64_t seed = given ? std::strtoull(given, nullptr, 10) : std::random_device{}();
    INFO("seed " << seed);
    std::mt19937_64 dice(seed);
    Cluster c("chaos", seed);
    if (seed / 2 % 2) c.turn_bytes = 1 + seed / 4 % 300;
    c.first = c.n = 1 + dice() % 3;
    if (seed % 2) c.keep = 20;
    if (seed % 3) c.settled = 100ms;
    for (size_t i = 0; i < c.n; i++) must(c.open(i));
    Ids now;
    for (uint64_t id = 1; id <= c.first; id++) now.push_back(id);
    const auto actors = c.actors(4);
    // The clients take any server that ever was.
    Busy b(c, actors, 0);
    std::vector<std::thread> clients;
    std::string moves;
    size_t moved = 0;
    for (size_t k = 0; k < 4; k++) clients.emplace_back([&, k] {
        std::mt19937_64 dice(seed + k);
        while (!b.stops) {
            const uint64_t a = actors[dice() % 4], then = dice() % 4 ? 0 : actors[dice() % 4];
            const auto s = c.at(dice() % Cluster::MOST);
            if (!s) continue;
            const uint64_t attempt = ++b.attempts;
            const auto r = s->send(a, number(attempt, then));
            const std::lock_guard guard(b.lock);
            if (r) b.done.insert(attempt);
            else if (error_code(r.error()) == ErrorCode::REFUSED) b.refused.insert(attempt);
            else if (error_code(r.error()) == ErrorCode::CLOSED) b.unknown++;
            else if (!r.error().message().contains("is not open: ")) b.others++;
        }
    });
    c.net.bad = 3;
    const auto till = std::chrono::steady_clock::now() + 10s;
    while (std::chrono::steady_clock::now() < till && c.n + 2 < Cluster::MOST)
    {
        // Some stay, some are new.
        Ids next;
        for (const uint64_t id: now) if (dice() % 3) next.push_back(id);
        for (size_t k = next.empty() ? 1 : 0; k < 3 && next.size() < 5 && (dice() % 2 || next.empty()); k++) next.push_back(comes(c) + 1);
        for (const uint64_t id: next) moves += std::format("{} ", id);
        moves += "; ";
        const auto ask = [&] {
            const Ids& all = dice() % 2 ? now : next;                   // a new one may know of nobody
            const auto s = c.at(size_t(all[dice() % all.size()]) - 1);
            Told t;
            if (s) s->set_servers(next, t.then());
            return std::pair(s, std::move(t));
        };
        auto asked = ask();
        const auto longest = std::chrono::steady_clock::now() + 60s;
        for (bool over = false; !over;) {
            // Somebody is lost for a while; also whoever was asked.
            if (dice() % 2) {
                Ids all = now;
                all.insert(all.end(), next.begin(), next.end());
                const size_t one = size_t(all[dice() % all.size()]) - 1;
                if (dice() % 2) {
                    if (asked.first == c.at(one)) asked.first.reset();
                    c.close(one, dice() % 2);
                    std::this_thread::sleep_for(std::chrono::milliseconds(dice() % 300));
                    must(c.open(one));
                }
                else {
                    c.net.part(one + 1, true);
                    std::this_thread::sleep_for(std::chrono::milliseconds(dice() % 500));
                    c.net.part(one + 1, false);
                }
            }
            if (!asked.first || asked.second.is(std::chrono::milliseconds(dice() % 2000))) {
                over = asked.first && asked.second.f.get();
                if (!over) asked = ask();
            }
            if (std::chrono::steady_clock::now() > longest) {
                for (size_t i = 0; i < c.n; i++) if (const auto s = c.at(i)) for (uint64_t k = 0; const auto& x: s->stats()) {
                    std::string line = std::format("server {}, shard {}: leader {}, waits `{}`, useless `{}`, servers", i + 1, k, s->leader(k), x.waits, x.useless);
                    for (const uint64_t id: x.servers) line += std::format(" {}", id);
                    for (const uint64_t id: x.learners) line += std::format(" ({})", id);
                    UNSCOPED_INFO(line);
                    k++;
                }
                b.stops = true;
                for (auto& t: clients) t.join();
                INFO(moves);
                FAIL("the servers do not become those that were asked for");
            }
        }
        asked.first.reset();
        // Those that went are closed, and what they had is gone.
        for (const uint64_t id: now) if (!std::ranges::contains(next, id)) {
            c.close(size_t(id) - 1, dice() % 2);
            fs::remove_all(c.dir(size_t(id) - 1));
        }
        now = next;
        moved++;
    }
    c.net.bad = 0;
    std::ranges::sort(now);
    INFO(moves);
    for (const uint64_t id: now) CHECK(in(20s, [&] { return has(c, size_t(id) - 1, now); }));
    const size_t before = b.so_far();
    CHECK(in(20s, [&] { return b.so_far() > before + 100; }));
    b.stops = true;
    for (auto& t: clients) t.join();
    CHECK(moved > 1);
    b.end();
}
