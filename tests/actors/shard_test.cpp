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

// A shard's laws (docs/actors-shard-design.md, 9) with a body that knows them: each message has its
// sender and its number, and whoever gets one looks whether it is the next.

#include <memoria/actors/shard.hpp>

#include <memoria/circuit/packed.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "seeds.hpp"

#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <random>
#include <set>

#include <unistd.h>

using namespace memoria;
using namespace memoria::actors;
using Catch::Matchers::ContainsSubstring;
using circuit::PackReader;
using circuit::PackWriter;
namespace fs = std::filesystem;

namespace {

struct Dir {
    fs::path path;
    explicit Dir(std::string_view name): path(fs::temp_directory_path() / std::format("memoria-actors-{}-{}", name, ::getpid()))
    {
        fs::remove_all(path);
        fs::create_directories(path);
    }
    ~Dir() { std::error_code ec; fs::remove_all(path, ec); }
    std::string operator/(std::string_view f) const { return (path / f).string(); }
};

template <typename T>
T must(Expected<T> v)
{
    if (!v) FAIL(v.error().message());
    if constexpr (!std::is_void_v<T>) return std::move(*v);
}
template <typename T>
std::string message_of(const Expected<T>& v) { return v ? std::string("no error") : std::string(v.error().message()); }

// What the bodies of a test have in common, which is nothing that a body may ask in earnest.
struct World {
    std::vector<uint64_t> actors;       // whom they send to
    int fail_writes{};                  // one of so many states cannot be written
    std::mt19937_64 chance{1};
    size_t broken{};                    // laws
};

enum: uint8_t { SEND, BAD, SLEEP };

// To a ledger: who sent it, its number among those from there to here, how many more are to be sent for it, and what is special about it.
Bytes note(uint64_t from, uint64_t number, uint64_t hops, uint8_t is)
{
    PackWriter w;
    w.number(from);
    w.number(number);
    w.number(hops);
    w.byte(is);
    w.out.resize(w.out.size() + number % 7 * 40);       // some are longer
    return std::move(w.out);
}

struct Ledger final: Body {
    World& world;
    uint64_t self;
    std::map<uint64_t, uint64_t> got, sent;
    uint64_t hash{}, last{}, ticks{}, kept{};
    int64_t time{std::numeric_limits<int64_t>::min()};
    std::optional<int64_t> alarm;
    bool dead{};

    Ledger(World& w, uint64_t n): world(w), self(n) {}

    Expected<bool> open(circuit::Shelf& shelf) override
    {
        bool there = false;
        size_t parts = 0;
        LOGOS_TRY_VOID(shelf.each(std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max(), [&](int64_t n, std::span<const uint8_t> v) -> Expected<bool> {
            parts++;
            PackReader r(v);
            if (r.number() != self) return make_error(ErrorCode::CORRUPT_DATA, "another's part {} on my shelf", n);     // B4
            if (n == 5) {
                there = true;
                for (auto* const m: {&got, &sent}) {
                    for (size_t i = r.number(); i > 0; i--) {
                        const uint64_t a = r.number();
                        m->emplace(a, r.number());
                    }
                }
                hash = r.fixed();
                last = r.number();
                ticks = r.number();
                time = int64_t(r.fixed());
                kept = r.number();
                if (r.byte()) alarm = int64_t(r.fixed());
            }
            return true;
        }));
        if (there && parts != 3) return make_error(ErrorCode::CORRUPT_DATA, "{} parts, and there were 3", parts);
        return there;
    }
    Expected<void> take(const Entry& e, std::vector<Message>& out) override
    {
        if (dead) world.broken++;
        if (e.number <= last || e.time < time) world.broken++;
        last = e.number;
        time = e.time;
        hash = (hash ^ uint64_t(e.time) ^ e.number) * 0x9e3779b97f4a7c15ull + e.bytes.size();
        if (e.tick) {
            if (!alarm) world.broken++;
            if (alarm > e.time) return {};      // put off by an entry that was before the tick in the queue
            alarm.reset();
            ticks++;
            send(out, OUTSIDE, 0);
            return {};
        }
        PackReader r(e.bytes);
        const uint64_t from = r.number(), number = r.number(), hops = r.number();
        const uint8_t is = r.byte();
        if (is == BAD) {
            send(out, OUTSIDE, 0);              // which nobody may see (B3)
            got.clear();
            dead = true;
            return make_error(ErrorCode::INVALID_ARGUMENT, "a bad message, {}", number);
        }
        if (number != ++got[from]) world.broken++;                  // B1
        hash += from * 31 + hops;
        if (is == SLEEP) alarm = e.time + 5 + int64_t(hash % 20);
        for (uint64_t h = hops; h > 0; h -= std::min<uint64_t>(h, 2)) {
            const uint64_t to = hash >> 7 & 3 ? world.actors[(hash >> 9) % world.actors.size()] : OUTSIDE;
            send(out, to, h / 2);
            hash = hash * 0x9e3779b97f4a7c15ull + 1;
        }
        return {};
    }
    void send(std::vector<Message>& out, uint64_t to, uint64_t hops) { out.push_back({to, note(self, ++sent[to], hops, SEND)}); }

    std::optional<int64_t> wake() const override { return alarm; }
    Expected<void> write(circuit::Shelf& shelf) override
    {
        if (dead) world.broken++;
        if (world.fail_writes && world.chance() % uint64_t(world.fail_writes) == 0) return make_error(ErrorCode::IO, "no room for {}", self);
        PackWriter w;
        w.number(self);
        for (const auto* const m: {&got, &sent}) {
            w.number(m->size());
            for (const auto& [a, n]: *m) {
                w.number(a);
                w.number(n);
            }
        }
        w.fixed(hash);
        w.number(last);
        w.number(ticks);
        w.fixed(uint64_t(time));
        w.number(kept + 1);
        w.byte(alarm.has_value());
        if (alarm) w.fixed(uint64_t(*alarm));
        PackWriter own;
        own.number(self);
        LOGOS_TRY_VOID(shelf.drop(std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max()));
        LOGOS_TRY_VOID(shelf.put(-int64_t(kept) - 1, own.out));     // before all others
        LOGOS_TRY_VOID(shelf.put(int64_t(1) << 62, own.out));       // and after
        return shelf.put(5, w.out);
    }
    void done(bool committed) noexcept override { kept += committed; }
};

Maker ledgers(World& world)
{
    return [&world](std::string_view type, uint64_t actor) -> Expected<std::unique_ptr<Body>> {
        if (type != "ledger") return make_error(ErrorCode::NOT_FOUND, "there is no type `{}`", type);
        return std::make_unique<Ledger>(world, actor);
    };
}

// All there is to know of an actor, but how often it was written.
std::string told(Shard& shard, uint64_t actor)
{
    std::string s;
    must(shard.look(actor, [&](Body& b) {
        const auto& l = static_cast<const Ledger&>(b);
        s = std::format("{} {} {} {} {}:", l.hash, l.last, l.ticks, l.time, l.alarm.value_or(-1));
        for (const auto& [a, n]: l.got) s += std::format(" <{}:{}", a, n);
        for (const auto& [a, n]: l.sent) s += std::format(" >{}:{}", a, n);
    }));
    return s;
}

// Till nothing waits, the clock standing still.
void rest(Shard& shard, int64_t now)
{
    for (int i = 0; shard.busy(); i++) {
        REQUIRE(i < 100'000);
        must(shard.turn(now));
    }
}

// What was sent to an actor was taken by it, each once, and in order: the bodies looked at that. `from_outside`: how many were accepted.
void check_ledgers(Shard& shard, const World& world, const std::map<uint64_t, uint64_t>& from_outside, uint64_t outside_got)
{
    std::map<std::pair<uint64_t, uint64_t>, uint64_t> sent, got;
    for (const auto& [to, n]: from_outside) sent[{OUTSIDE, to}] = n;
    for (const uint64_t a: world.actors) {
        must(shard.look(a, [&](Body& b) {
            const auto& l = static_cast<const Ledger&>(b);
            for (const auto& [to, n]: l.sent) sent[{a, to}] = n;
            for (const auto& [from, n]: l.got) got[{from, a}] = n;
        }));
    }
    uint64_t out = 0;
    std::erase_if(sent, [&](const auto& e) {
        if (e.first.second != OUTSIDE) return e.second == 0;
        out += e.second;
        return true;
    });
    CHECK(sent == got);
    CHECK(out == outside_got);
    CHECK(world.broken == 0);
    CHECK(shard.stuck().empty());
}

}

TEST_CASE("what is sent is taken once and in order, whatever crashes (B1, B2, B3)", "[shard]")
{
    size_t crashes = 0, copies = 0, undone = 0, bad = 0, again = 0, states = 0, ticks = 0, taken = 0;
    const Dir dir("once");
    for (const uint64_t seed: seeds(60)) {
        INFO("seed " << seed);
        std::mt19937_64 dice(seed);
        const auto pick = [&](uint64_t n) { return dice() % n; };
        World world;
        world.chance.seed(seed);
        Shard::Settings settings;
        settings.cache_mb = 8;
        settings.keep_entries = 1 + pick(seed % 2 ? 4 : 60);
        settings.loaded = pick(8);
        settings.turn = 1 + pick(seed % 3 ? 10 : 300);
        settings.durable = pick(2);
        const std::string path = dir / std::format("shard{}", seed), copy = path + "-copy";
        auto shard = must(Shard::open(path, settings, ledgers(world)));
        for (uint64_t i = 2 + pick(10); i > 0; i--) world.actors.push_back(must(shard->make("ledger")));
        must(shard->turn(0));

        std::map<uint64_t, uint64_t> accepted, trying;          // by actor: messages from outside
        std::map<uint64_t, uint64_t> out_of;                    // by actor: what went out
        uint64_t out = 0, out_seen = 0, refused = 0, refused_seen = 0, bad_sent = 0;
        int64_t now = 0;
        // Whoever is outside takes what went out, and says so a little later or never.
        const auto carry = [&](Shard& from) {
            must(from.outgoing(out_seen, [&](const Shard::Out& o) {
                CHECK(o.number == out_seen + 1);
                CHECK(o.to == OUTSIDE);
                PackReader r(o.bytes);
                CHECK(r.number() == o.from);
                CHECK(r.number() == ++out_of[o.from]);
                out_seen = o.number;
                out++;
                return pick(10) > 0;
            }));
            must(from.refused([&](const Shard::Refused& f) {
                if (f.number <= refused_seen) return true;          // again, after a crash
                CHECK(f.number == refused_seen + 1);
                CHECK_THAT(std::string(f.why), ContainsSubstring("a bad message"));
                refused_seen = f.number;
                refused++;
                from.forget_refused(f.number);
                return true;
            }));
            if (pick(2)) from.taken(out_seen);
        };
        for (int i = 0; i < 40; i++) {
            now += int64_t(pick(4));
            trying = accepted;
            uint64_t bad_now = 0;
            for (uint64_t n = pick(6); n > 0; n--) {
                const uint64_t to = world.actors[pick(world.actors.size())];
                const uint64_t is = pick(12);
                if (is == 0) {
                    must(shard->send(to, note(OUTSIDE, 0, 0, BAD)));
                    bad_now++;
                }
                else must(shard->send(to, note(OUTSIDE, ++trying[to], pick(14), is < 3 ? SLEEP : SEND)));
            }
            world.fail_writes = pick(4) ? 0 : 3;
            const auto n = shard->turn(now);
            if (n) {
                accepted = trying;
                bad_sent += bad_now;
                carry(*shard);
            }
            else {
                CHECK_THAT(message_of(n), ContainsSubstring("no room for"));
                undone++;
            }
            if (pick(6) == 0 && !shard->keep()) undone++;
            world.fail_writes = 0;
            if (settings.durable && pick(6) == 0) {
                // A copy of the file is the shard after a loss of power; it comes to rest alone.
                fs::copy_file(path, copy, fs::copy_options::overwrite_existing);
                Shard::Settings other = settings;
                other.turn = 100;
                other.loaded = 3;
                auto alone = must(Shard::open(copy, other, ledgers(world)));
                rest(*alone, now);
                uint64_t more = 0;
                must(alone->outgoing(out_seen, [&](const Shard::Out&) { more++; return true; }));
                check_ledgers(*alone, world, accepted, out + more);
                copies++;
            }
            if (pick(5) == 0) {
                again += shard->stats().again;
                states += shard->stats().states;
                if (!settings.durable) must(shard->turn(now));
                shard.reset();
                settings.turn = 1 + pick(50);
                settings.keep_entries = 1 + pick(20);
                shard = must(Shard::open(path, settings, ledgers(world)));
                crashes++;
            }
        }
        // To the end, the alarms too.
        for (int i = 0; shard->busy() || shard->wake(); i++) {
            REQUIRE(i < 100'000);
            if (!shard->busy()) now = std::max(now, *shard->wake());
            must(shard->turn(now));
            carry(*shard);
        }
        const auto left = [&] {
            uint64_t n = 0;
            must(shard->outgoing(out_seen, [&](const Shard::Out&) { n++; return true; }));
            return n;
        };
        while (left()) carry(*shard);
        check_ledgers(*shard, world, accepted, out);
        CHECK(refused == bad_sent);
        // And all of it once more from the disk.
        std::vector<std::string> was;
        for (const uint64_t a: world.actors) {
            was.push_back(told(*shard, a));
            must(shard->look(a, [&](Body& b) { ticks += static_cast<Ledger&>(b).ticks; }));
        }
        must(shard->keep());
        CHECK(shard->stats().loaded <= std::max<size_t>(settings.loaded, 0));
        taken += shard->stats().taken;
        shard.reset();
        shard = must(Shard::open(path, settings, ledgers(world)));
        CHECK_FALSE(shard->busy());
        for (size_t i = 0; i < was.size(); i++) CHECK(told(*shard, world.actors[i]) == was[i]);
        bad += refused;
        shard.reset();
        fs::remove(path);
        fs::remove(copy);
    }
    CHECK(crashes > 100);
    CHECK(copies > 50);
    CHECK(undone > 50);
    CHECK(bad > 50);
    CHECK(again > 100);
    CHECK(states > 500);
    CHECK(ticks > 50);
    CHECK(taken > 1000);
}

TEST_CASE("actors come and go", "[shard]")
{
    const Dir dir("go");
    World world;
    Shard::Settings settings;
    settings.longest = 3;
    auto shard = must(Shard::open(dir / "a", settings, ledgers(world)));
    CHECK_THAT(message_of(shard->make("ledgre")), ContainsSubstring("there is no type `ledgre`"));
    const uint64_t a = must(shard->make("ledger")), b = must(shard->make("ledger"));
    world.actors = {a, b};
    CHECK(a != b);
    must(shard->turn(1));
    CHECK_FALSE(shard->busy());
    CHECK_THAT(message_of(shard->send(12345, {})), ContainsSubstring("there is no actor 12345 here"));
    CHECK_THAT(message_of(shard->send(actor_of(3, number_of(a)), {})), ContainsSubstring("there is no actor"));
    for (uint64_t i = 1; i <= 3; i++) must(shard->send(a, note(OUTSIDE, i, 0, SEND)));
    CHECK_THAT(message_of(shard->send(a, note(OUTSIDE, 4, 0, SEND))), ContainsSubstring("3 messages wait for the actor"));
    must(shard->turn(1));
    must(shard->send(a, note(OUTSIDE, 4, 0, SEND)));
    must(shard->send(b, note(OUTSIDE, 1, 0, SEND)));
    must(shard->turn(2));
    must(shard->keep());

    // One goes, with a message on its way to it.
    must(shard->send(b, note(OUTSIDE, 2, 0, SEND)));
    must(shard->unmake(b));
    CHECK_THAT(message_of(shard->send(b, {})), ContainsSubstring("there is no actor"));
    must(shard->turn(3));
    std::vector<std::string> why;
    must(shard->refused([&](const Shard::Refused& r) {
        CHECK(r.actor == b);
        CHECK(r.entry == 0);
        why.emplace_back(r.why);
        return true;
    }));
    CHECK(why == std::vector<std::string>{"there is no such actor"});
    shard.reset();
    shard = must(Shard::open(dir / "a", settings, ledgers(world)));
    CHECK_THAT(message_of(shard->look(b, [](Body&) {})), ContainsSubstring("there is no actor"));
    CHECK_THAT(told(*shard, a), ContainsSubstring("<0:4"));
    // Its number is not given again, though it was the last.
    CHECK(must(shard->make("ledger")) > b);
    must(shard->turn(4));
    CHECK(world.broken == 0);
}

TEST_CASE("an actor whose state cannot be read stops alone", "[shard]")
{
    const Dir dir("stuck");
    World world;
    bool ill = false;
    const Maker maker = [&](std::string_view type, uint64_t actor) -> Expected<std::unique_ptr<Body>> {
        if (ill && actor == world.actors[0]) return make_error(ErrorCode::UNSUPPORTED, "the type `{}` is of another version", type);
        return std::make_unique<Ledger>(world, actor);
    };
    auto shard = must(Shard::open(dir / "a", {}, maker));
    for (int i = 0; i < 2; i++) world.actors.push_back(must(shard->make("ledger")));
    must(shard->turn(1));
    const auto [a, b] = std::pair{world.actors[0], world.actors[1]};
    for (const uint64_t n: {a, b}) must(shard->send(n, note(OUTSIDE, 1, 0, SEND)));
    must(shard->turn(1));
    shard.reset();
    ill = true;
    shard = must(Shard::open(dir / "a", {}, maker));
    for (const uint64_t n: {a, b}) must(shard->send(n, note(OUTSIDE, 2, 0, SEND)));
    must(shard->turn(1));
    REQUIRE(shard->stuck().size() == 1);
    CHECK(shard->stuck()[0].first == a);
    CHECK_THAT(shard->stuck()[0].second, ContainsSubstring("of another version"));
    CHECK_THAT(told(*shard, b), ContainsSubstring("<0:2"));
    CHECK_FALSE(shard->busy());
    // Healed, it goes on, and has lost nothing.
    ill = false;
    shard.reset();
    shard = must(Shard::open(dir / "a", {}, maker));
    must(shard->turn(1));
    CHECK_THAT(told(*shard, a), ContainsSubstring("<0:2"));
    CHECK(world.broken == 0);
}

TEST_CASE("messages between shards come once", "[shard]")
{
    const Dir dir("two");
    World world;
    std::unique_ptr<Shard> shards[2];
    const auto open = [&](uint64_t i) {
        Shard::Settings s;
        s.index = i;
        s.turn = 7;
        shards[i] = must(Shard::open(dir / std::format("s{}", i), s, ledgers(world)));
    };
    for (uint64_t i = 0; i < 2; i++) {
        open(i);
        for (int n = 0; n < 3; n++) world.actors.push_back(must(shards[i]->make("ledger")));
        must(shards[i]->turn(0));
    }
    CHECK(shard_of(world.actors[5]) == 1);
    CHECK_THAT(message_of(shards[0]->receive(1, 1, world.actors[5], {})), ContainsSubstring("came to the shard 0"));
    std::mt19937_64 dice(7);
    std::map<uint64_t, uint64_t> accepted;
    uint64_t outside = 0, twice = 0, seen[2]{};
    for (int i = 0; i < 400; i++) {
        const uint64_t from = dice() % 2, to = 1 - from;
        if (i < 60) {
            const uint64_t a = world.actors[from * 3 + dice() % 3];
            must(shards[from]->send(a, note(OUTSIDE, ++accepted[a], dice() % 12, SEND)));
        }
        must(shards[from]->turn(i));
        // Each time all that the sender still has: it was not told what came.
        uint64_t last = 0;
        must(shards[from]->outgoing(0, [&](const Shard::Out& o) {
            last = o.number;
            if (o.to != OUTSIDE) twice += !must(shards[to]->receive(from, o.number, o.to, Bytes(o.bytes.begin(), o.bytes.end())));
            else if (o.number > seen[from]) outside++;
            seen[from] = std::max(seen[from], o.number);
            return true;
        }));
        must(shards[to]->turn(i));
        if (dice() % 3 == 0) shards[from]->taken(last);
        if (dice() % 9 == 0) {
            const uint64_t n = dice() % 2;
            shards[n].reset();
            open(n);
        }
    }
    CHECK(twice > 50);
    std::map<std::pair<uint64_t, uint64_t>, uint64_t> sent, got;
    uint64_t out = 0;
    for (const auto& [a, n]: accepted) sent[{OUTSIDE, a}] = n;
    for (const uint64_t a: world.actors) {
        must(shards[shard_of(a)]->look(a, [&](Body& b) {
            const auto& l = static_cast<const Ledger&>(b);
            for (const auto& [t, n]: l.sent) {
                if (t == OUTSIDE) out += n;
                else sent[{a, t}] = n;
            }
            for (const auto& [f, n]: l.got) got[{f, a}] = n;
        }));
    }
    CHECK(sent == got);
    CHECK(out == outside);
    CHECK(world.broken == 0);
}

TEST_CASE("what is no shard is refused", "[shard]")
{
    const Dir dir("none");
    World world;
    const auto refused = [&](const std::string& p) { return message_of(Shard::open(p, {}, ledgers(world))); };
    std::ofstream(dir / "text") << "not a store";
    CHECK_THAT(refused(dir / "text"), ContainsSubstring("is not a shard of actors"));
    const auto one = must(Shard::open(dir / "one", {}, ledgers(world)));
    CHECK(refused(dir / "one") != "no error");
    CHECK(refused(dir / "nowhere/one") != "no error");
    Shard::Settings bad;
    bad.index = 1 << 16;
    CHECK_THAT(message_of(Shard::open(dir / "two", bad, ledgers(world))), ContainsSubstring("a shard's index is below 65536"));
}
