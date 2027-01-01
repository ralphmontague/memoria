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

#include <memoria/api/common/ctr_ranges.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/machine/entry_bytes.hpp>
#include <memoria/memoria.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>

#include <memoria/circuit/packed.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "seeds.hpp"
#include "teller.hpp"

#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <tuple>

#include <unistd.h>

using namespace memoria;
using namespace memoria::actors;
using Catch::Matchers::ContainsSubstring;
using test::Teller;
using test::list_size;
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
    bool closes{};                      // whoever has the shard ends: a step says CLOSED
    size_t again{};                     // entries that a body may have had
    size_t weight{};                    // of each body
};

enum: uint8_t { SEND, BAD, SLEEP };

// To a ledger: who sent it, its number among those from there to here, how many more are to be sent for it, and what is special about it.
actors::Bytes note(uint64_t from, uint64_t number, uint64_t hops, uint8_t is)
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
        if (world.closes) {
            dead = true;
            return make_error(ErrorCode::CLOSED, "the end");
        }
        world.again += e.again;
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
    size_t bytes() const override { return world.weight; }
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
        settings.queue_bytes = list_size(pick(5));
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
                must(shard->check());
                accepted = trying;
                bad_sent += bad_now;
                carry(*shard);
            }
            else {
                CHECK_THAT(message_of(n), ContainsSubstring("no room for"));
                undone++;
            }
            if (pick(6) == 0 && !shard->keep()) undone++;
            must(shard->check());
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
                settings.queue_bytes = list_size(pick(5));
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

TEST_CASE("a step that was stopped is no failure of its entry", "[shard]")
{
    const Dir dir("stopped");
    const std::string file = (dir.path / "shard").string();
    World world;
    Shard::Settings one;
    one.turn = 1;
    uint64_t a = 0;
    {
        auto shard = must(Shard::open(file, one, ledgers(world)));
        a = must(shard->make("ledger"));
        world.actors = {a};
        for (uint64_t i = 1; i <= 3; i++) must(shard->send(a, note(OUTSIDE, i, 0, SEND)));
        must(shard->turn(1));                   // the first is taken, all are in the store
        world.closes = true;
        const auto r = shard->turn(2);
        REQUIRE_FALSE(r);
        CHECK(error_code(r.error()) == ErrorCode::CLOSED);
        CHECK(shard->stats().refused == 0);
    }
    world.closes = false;
    world.again = 0;
    auto shard = must(Shard::open(file, one, ledgers(world)));
    rest(*shard, 3);
    CHECK(world.again == 3);
    must(shard->look(a, [&](Body& b) { CHECK(static_cast<const Ledger&>(b).got.at(OUTSIDE) == 3); }));
    CHECK(shard->stats().refused == 0);
    CHECK(world.broken == 0);
}

TEST_CASE("actors that take too much memory go to sleep", "[shard]")
{
    const Dir dir("heavy");
    World world;
    Shard::Settings settings;
    settings.memory = 1000;
    settings.stays = {};
    auto shard = must(Shard::open(dir / "a", settings, ledgers(world)));
    for (int i = 0; i < 20; i++) world.actors.push_back(must(shard->make("ledger")));
    std::map<uint64_t, uint64_t> sent;
    const auto all = [&](int64_t now) {
        for (const uint64_t a: world.actors) {
            must(shard->send(a, note(OUTSIDE, ++sent[a], 0, SEND)));
            must(shard->turn(now));
        }
    };
    all(1);
    CHECK(shard->stats().loaded == 20);
    world.weight = 100;
    all(2);
    CHECK(shard->stats().loaded <= 11);
    CHECK(shard->stats().bytes <= 1100);
    check_ledgers(*shard, world, sent, 0);
    // Those that were not idle for long stay, whatever they take, and so do all while the shards together take less.
    for (const bool together: {false, true}) {
        if (together) {
            settings.together = std::make_shared<Shard::Memory>(size_t{1} << 30);
            settings.together->bytes = 77;
        }
        else {
            settings.stays = std::chrono::hours(1);
        }
        must(shard->keep());
        shard.reset();
        world.weight = 5000;
        shard = must(Shard::open(dir / "a", settings, ledgers(world)));
        all(3 + together);
        CHECK(shard->stats().loaded == 20);
        CHECK(shard->stats().bytes == 100'000);
        if (together) {
            CHECK(settings.together->bytes == 100'077);
            shard.reset();
            CHECK(settings.together->bytes == 77);
        }
        settings.stays = {};
    }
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

// A disk's error may pass: nobody opens the shard again for it.
TEST_CASE("an actor whose state the disk did not give is tried again", "[shard]")
{
    const Dir dir("again");
    World world;
    bool ill = false;
    size_t asked = 0;
    const Maker maker = [&](std::string_view, uint64_t actor) -> Expected<std::unique_ptr<Body>> {
        if (ill && actor == world.actors[0]) {
            asked++;
            return make_error(ErrorCode::IO, "a read failed");
        }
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
    int64_t now = 1000;
    for (const uint64_t n: {a, b}) must(shard->send(n, note(OUTSIDE, 2, 0, SEND)));
    must(shard->turn(now));
    CHECK_THAT(told(*shard, b), ContainsSubstring("<0:2"));
    REQUIRE(shard->stuck().size() == 1);
    CHECK_FALSE(shard->busy());
    // Each time later, and at last once a minute; what comes meanwhile waits.
    int64_t pause = 100;
    for (int i = 0; i < 12; i++) {
        REQUIRE(shard->wake() == now + pause);
        must(shard->turn(now + pause - 1));
        CHECK(asked == size_t(i) + 1);
        must(shard->send(a, note(OUTSIDE, uint64_t(3 + i), 0, SEND)));
        must(shard->turn(now + pause - 1));
        now += pause;
        must(shard->turn(now));
        CHECK(asked == size_t(i) + 2);
        REQUIRE(shard->stuck().size() == 1);
        pause = std::min<int64_t>(2 * pause, 60'000);
    }
    ill = false;
    must(shard->turn(now + pause));
    CHECK(shard->stuck().empty());
    CHECK_FALSE(shard->wake());
    const auto all = told(*shard, a);
    CHECK_THAT(all, ContainsSubstring("<0:14"));       // the last of them; one that is missing counts as broken
    // And so it is after an open.
    shard.reset();
    shard = must(Shard::open(dir / "a", {}, maker));
    must(shard->turn(now + pause + 1));
    CHECK(told(*shard, a) == all);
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
            if (o.to != OUTSIDE) twice += !must(shards[to]->receive(from, o.number, o.to, actors::Bytes(o.bytes.begin(), o.bytes.end())));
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

// ---- Types that actors take (docs/reeve-actors-design.md, 9)

namespace {

// Of the type `v@N`. A message says which version is the least that may take it. Every fifth version does not go over, every seventh fails at it.
struct Versioned final: Body {
    struct World {
        size_t broken{}, went{}, stayed{}, failed{};
        int fail_writes{};
        std::mt19937_64 chance{1};
    };
    World& world;
    const uint64_t self, version;
    uint64_t taken{};
    std::vector<uint64_t> way;                          // the versions that it was

    Versioned(World& w, uint64_t n, uint64_t v): world(w), self(n), version(v), way{v} {}
    static bool goes(uint64_t v) { return v % 5 && v % 7; }

    Expected<bool> open(circuit::Shelf& shelf) override
    {
        bool there = false;
        LOGOS_TRY_VOID(shelf.each(0, 1000, [&](int64_t n, std::span<const uint8_t> v) -> Expected<bool> {
            PackReader r(v);
            if (r.number() != version) return make_error(ErrorCode::CORRUPT_DATA, "the state is another version's");
            if (n > 0) return true;
            there = true;
            taken = r.number();
            way.resize(r.number());
            for (auto& w: way) w = r.number();
            return true;
        }));
        return there;
    }
    Expected<void> take(const Entry& e, std::vector<Message>& out) override
    {
        PackReader r(e.bytes);
        const uint64_t least = r.number(), to = r.number();
        if (version < least) world.broken++;
        taken++;
        if (to) {
            PackWriter w;
            w.number(0);
            w.number(0);
            out.push_back({to, std::move(w.out)});
        }
        return {};
    }
    Expected<bool> follow(Body& before, const Entry&, std::vector<Message>& out) override
    {
        const auto& b = static_cast<const Versioned&>(before);
        if (version % 7 == 0) {
            world.failed++;
            return make_error(ErrorCode::INVALID_ARGUMENT, "the version {} fails", version);
        }
        if (version % 5 == 0) {
            world.stayed++;
            out.push_back({LOST, {}});
            return false;
        }
        if (b.version >= version) world.broken++;
        taken = b.taken;
        way = b.way;
        way.push_back(version);
        world.went++;
        return true;
    }
    std::optional<int64_t> wake() const override { return {}; }
    Expected<void> write(circuit::Shelf& shelf) override
    {
        if (world.fail_writes && world.chance() % uint64_t(world.fail_writes) == 0) return make_error(ErrorCode::IO, "no room for {}", self);
        PackWriter w, own;
        w.number(version);
        w.number(taken);
        w.number(way.size());
        for (const auto v: way) w.number(v);
        own.number(version);
        LOGOS_TRY_VOID(shelf.put(int64_t(version) + 1, own.out));       // a part that no other version writes over
        return shelf.put(0, w.out);
    }
    void done(bool) noexcept override {}
};

}

TEST_CASE("actors take new types in their order, whatever crashes (S8)", "[shard][versions]")
{
    size_t crashes = 0, undone = 0, went = 0, stayed = 0, failed = 0, idle = 0, late = 0;
    const Dir dir("versions");
    for (const uint64_t seed: seeds(80)) {
        INFO("seed " << seed);
        std::mt19937_64 dice(seed);
        const auto pick = [&](uint64_t n) { return dice() % n; };
        Versioned::World world;
        world.chance.seed(seed);
        const Maker maker = [&world](std::string_view type, uint64_t actor) -> Expected<std::unique_ptr<Body>> {
            if (type == "plain") return std::make_unique<Versioned>(world, actor, 0);
            return std::make_unique<Versioned>(world, actor, std::stoull(std::string(type.substr(2))));
        };
        const auto type = [](uint64_t v) { return std::format("v@{}", v); };
        Shard::Settings settings;
        settings.cache_mb = 8;
        settings.keep_entries = 1 + pick(20);
        settings.queue_bytes = list_size(pick(5));
        settings.loaded = pick(8);
        settings.turn = 1 + pick(seed % 3 ? 10 : 300);
        settings.follow = 1 + pick(5);
        settings.durable = false;
        const std::string path = dir / std::format("shard{}", seed);
        auto shard = must(Shard::open(path, settings, maker));
        // `least`: the last version told that goes over; what has it, and what is newer and does not, are both right.
        uint64_t told = 1, least = 1, next = 1;
        std::vector<uint64_t> known{1};                                 // those that were told since the open, and the last then: nobody comes with an older one
        std::map<uint64_t, uint64_t> sent;                              // by actor
        // Made of a former type, when those in between are forgotten perhaps: they are given the last one told, and stay if it does not go over.
        std::set<uint64_t> behind;
        const auto wants = [&](uint64_t a) { return behind.contains(a) ? Versioned::goes(told) ? told : 0 : least; };
        const uint64_t plain = must(shard->make("plain"));
        for (int i = 0; i < 3; i++) sent[must(shard->make(type(1)))] = 0;
        must(shard->turn(0));
        for (int i = 0; i < 40; i++) {
            const auto was = std::tuple(told, least, sent, known);
            for (uint64_t n = pick(5); n > 0; n--) {
                const uint64_t is = pick(8);
                if (is == 0) {
                    told = ++next;
                    known.push_back(told);
                    if (Versioned::goes(told)) least = told;
                    shard->follow(type(told));
                }
                else if (is == 1) sent[must(shard->make(type(told)))] = 0;
                else if (is == 2 && known.size() > 1) {                         // by one who has not heard of the last
                    const uint64_t a = must(shard->make(type(known[pick(known.size() - 1)])));
                    sent[a] = 0;
                    behind.insert(a);
                    late++;
                }
                else {
                    auto to = std::next(sent.begin(), ptrdiff_t(pick(sent.size())));
                    auto other = std::next(sent.begin(), ptrdiff_t(pick(sent.size())));
                    const bool more = pick(3) == 0;
                    PackWriter w;
                    w.number(wants(to->first));
                    w.number(more ? other->first : 0);
                    must(shard->send(to->first, std::move(w.out)));
                    to->second++;
                    other->second += more;
                }
            }
            world.fail_writes = pick(4) ? 0 : 6;
            if (!shard->turn(i)) {
                std::tie(told, least, sent, known) = was;
                undone++;
            }
            world.fail_writes = 0;
            if (pick(8) == 0) {
                must(shard->turn(i));
                shard.reset();
                shard = must(Shard::open(path, settings, maker));
                shard->follow(type(told));                              // as its host does, which knows what is the last
                must(shard->turn(i));
                known = {told};
                crashes++;
            }
            if (pick(4) == 0) {                                         // as an `ask` does
                const uint64_t a = std::next(sent.begin(), ptrdiff_t(pick(sent.size())))->first;
                must(shard->bring(a));
                while (shard->busy()) must(shard->turn(i));
                must(shard->look(a, [&](Body& b) { CHECK(static_cast<Versioned&>(b).version >= wants(a)); }));
            }
        }
        rest(*shard, 100);
        CHECK_FALSE(shard->following());
        const auto check = [&] {
            std::map<std::string, uint64_t, std::less<>> types{{"plain", 1}};
            for (const auto& [a, n]: sent) {
                must(shard->look(a, [&](Body& b) {
                    const auto& v = static_cast<const Versioned&>(b);
                    CHECK(v.version >= wants(a));
                    CHECK(v.taken == n);
                    CHECK(std::ranges::is_sorted(v.way));
                    idle += n == 0 && v.way.size() > 1;
                    types[type(v.version)]++;
                }));
                CHECK(must(shard->type(a)) != "plain");
            }
            CHECK(shard->types() == types);
            if (told > 1) CHECK(shard->told() == std::map<std::string, std::string, std::less<>>{{"v", type(told)}});
        };
        check();
        CHECK(must(shard->type(plain)) == "plain");
        must(shard->keep());
        shard.reset();
        shard = must(Shard::open(path, settings, maker));
        CHECK_FALSE(shard->busy());
        check();
        CHECK(world.broken == 0);
        went += world.went;
        stayed += world.stayed;
        failed += world.failed;
        shard.reset();
        fs::remove(path);
    }
    INFO(crashes << " crashes, " << undone << " undone, " << went << " went over, " << stayed << " stayed, " << failed << " failed, " << idle << " that nobody wrote to, " << late << " late");
    CHECK(crashes > 100);
    CHECK(undone > 50);
    CHECK(went > 1000);
    CHECK(stayed > 100);
    CHECK(failed > 100);
    CHECK(idle > 50);
    CHECK(late > 50);
}

TEST_CASE("a type told once more is tried once more", "[shard][versions]")
{
    const Dir dir("again");
    Versioned::World world;
    bool good = false;
    Shard::Settings settings;
    auto shard = must(Shard::open(dir / "a", settings, [&](std::string_view type, uint64_t actor) -> Expected<std::unique_ptr<Body>> {
        if (type == "v@2" && !good) return make_error(ErrorCode::IO, "the text of the version cannot be read");
        return std::make_unique<Versioned>(world, actor, std::stoull(std::string(type.substr(2))));
    }));
    const uint64_t a = must(shard->make("v@1"));
    must(shard->turn(1));
    shard->follow("v@1");                       // all have it, and the shard keeps that it was told
    rest(*shard, 1);
    shard->follow("v@1");
    CHECK_FALSE(shard->busy());
    for (int i = 0; i < 3; i++) {
        shard->follow("v@2");
        CHECK(shard->busy());
        rest(*shard, 2);
        CHECK(must(shard->type(a)) == "v@1");
    }
    std::vector<std::string> why;
    must(shard->refused([&](const Shard::Refused& r) { why.emplace_back(r.why); return true; }));
    CHECK(why == std::vector<std::string>(3, "the text of the version cannot be read"));
    good = true;
    shard->follow("v@2");
    rest(*shard, 3);
    CHECK(must(shard->type(a)) == "v@2");
    shard->follow("v@2");
    CHECK_FALSE(shard->busy());
}

// docs/shard-log-design.md: two shards that are given the same do the same, in the same order, whatever is in their memory and however often they
// are opened.
TEST_CASE("a turn does the same in each shard (SL3)", "[shard][same]")
{
    size_t opened = 0, waited = 0, refused = 0, ticks = 0, crossed = 0, unmade = 0, out = 0;
    const Dir dir("same");
    for (const uint64_t seed: seeds(100)) {
        INFO("seed " << seed);
        std::mt19937_64 dice(seed);
        const auto pick = [&](uint64_t n) { return dice() % n; };
        std::vector<uint64_t> all;
        const Maker maker = [&all](std::string_view type, uint64_t actor) -> Expected<std::unique_ptr<Body>> {
            return std::make_unique<Teller>(all, actor, type);
        };
        Shard::Settings one, two;
        one.cache_mb = two.cache_mb = 8;
        one.durable = two.durable = false;
        one.turn = two.turn = 1 + pick(seed % 3 ? 40 : 300);
        one.follow = two.follow = 1 + pick(4);
        one.refused_kept = two.refused_kept = pick(2) * 5;
        two.keep_entries = 1 + pick(6);
        two.queue_bytes = list_size(pick(5));
        two.loaded = pick(6);
        const std::string path = dir / std::format("a{}", seed), other = dir / std::format("b{}", seed);
        auto a = must(Shard::open(path, one, maker));
        auto b = must(Shard::open(other, two, maker));
        const auto both = [&](const auto& fn) {
            const auto x = fn(*a), y = fn(*b);
            REQUIRE(x == y);
            return x;
        };
        uint64_t version = 1, seen = 0;
        const auto make = [&](uint64_t v) {
            all.push_back(both([&](Shard& s) { return must(s.make(std::format("t@{}", v))); }));
        };
        for (int i = 0; i < 6; i++) make(1);
        int64_t now = 1;
        for (int i = 0; i < 60; i++) {
            now += int64_t(pick(4));
            for (uint64_t n = pick(8); n; n--) {
                const uint64_t to = all[pick(all.size())];
                switch (pick(16)) {
                case 0:
                    version++;
                    a->follow(std::format("t@{}", version));
                    b->follow(std::format("t@{}", version));
                    break;
                case 1:
                    make(1 + pick(version));
                    break;
                case 2:
                    if (both([&](Shard& s) { return bool(s.unmake(to)); })) unmade++;       // others write to it as before
                    break;
                case 3:
                    both([&](Shard& s) { return s.forward(77, {1, 2}); });
                    break;
                case 4:
                    a->lose(5, now, "lost", {});
                    b->lose(5, now, "lost", {});
                    break;
                default: {
                    PackWriter w;
                    w.number(pick(4));
                    w.number(pick(12));
                    both([&](Shard& s) { return message_of(s.send(to, actors::Bytes(w.out))); });
                }
                }
            }
            both([&](Shard& s) { return bool(s.turn(now)); });
            both([&](Shard& s) { return message_of(s.check()); });
            must(b->check());
            waited += a->busy();
            uint64_t last = seen;
            const auto went = both([&](Shard& s) {
                std::vector<std::string> l;
                must(s.outgoing(seen, [&](const Shard::Out& o) {
                    std::string t;
                    if (o.to == OUTSIDE && o.from != OUTSIDE) {
                        PackReader r(o.bytes);
                        const uint64_t entry = r.number(), at = r.fixed(), hash = r.fixed();
                        t = std::format(" entry {} at {}, {:x} {}", entry, at, hash, r.text());
                    }
                    l.push_back(std::format("{}: {} to {}{}", o.number, o.from, o.to, t));
                    last = o.number;
                    return true;
                }));
                return l;
            });
            seen = last;
            out += went.size();
            both([&](Shard& s) {
                std::vector<std::string> l;
                must(s.refused([&](const Shard::Refused& r) { l.push_back(std::format("{}: {}.{} at {}: {}", r.number, r.actor, r.entry, r.time, r.why)); return true; }));
                return l;
            });
            both([&](Shard& s) { return s.wake(); });
            both([&](Shard& s) { return s.types(); });
            both([&](Shard& s) { return s.following(); });
            if (pick(4) == 0) {
                a->taken(seen);
                b->taken(seen);
            }
            if (pick(5) == 0) (void)b->look(all[0], [](Body&) {});
            if (pick(6) == 0) must(b->keep());
            if (pick(3) == 0) {
                b.reset();
                two.keep_entries = 1 + pick(6);
                two.queue_bytes = list_size(pick(5));
                two.loaded = pick(6);
                b = must(Shard::open(other, two, maker));
                opened++;
            }
        }
        refused += a->stats().refused;
        crossed += a->stats().followed;
        for (const uint64_t n: all) {
            both([&](Shard& s) {
                std::string t;
                (void)s.look(n, [&](Body& x) { const auto& l = static_cast<Teller&>(x); t = std::format("{} {} {}", l.type, l.hash, l.alarm.value_or(-1)); });
                return t;
            });
        }
        CHECK(a->stuck().empty());
        CHECK(b->stuck().empty());
        ticks += a->wake().has_value();
        a.reset();
        b.reset();
        fs::remove(path);
        fs::remove(other);
    }
    CAPTURE(opened, waited, refused, ticks, crossed, unmade, out);
    CHECK(opened > 1000);
    CHECK(waited > 500);
    CHECK(refused > 1000);
    CHECK(crossed > 500);
    CHECK(unmade > 100);
    CHECK(out > 10'000);
}

namespace {

// The shard at `path`, closed, in format 4: it has no list. There was nothing in it.
void without_list(const std::string& path)
{
    using Values = Multimap<UUID, UTinyInt>;
    const auto store = open_oltp_store(U8String(path), SWMRParams());
    must(store->write([&](auto& txn) {
        txn.set_consistency_point(ConsistencyPoint::YES);
        ApiProfileCtrID<CoreApiProfile> id(1, 0x4d41, 0x4143, 1), list(1, 0x4d41, 0x4151, 1);
        id.set_type(ApiProfileCtrID<CoreApiProfile>::Type::TYPE1);
        list.set_type(ApiProfileCtrID<CoreApiProfile>::Type::TYPE1);
        txn.drop_ctr(list);
        const auto rows = find<Values>(txn, id);
        actors::Bytes buf, own;
        {
            const auto cur = ctr::lower_bound(*rows, UUID::make(2, 0));
            REQUIRE(cur);
            const auto bytes = machine::entry_bytes(cur, buf);
            own.assign(bytes.begin(), bytes.end());
        }
        REQUIRE(own[0] == 6);
        own[0] = 4;
        rows->upsert(UUID::make(2, 0), Span<const uint8_t>(own.data(), own.size()));
    }));
    store->close();
}

// The shard at `path`, closed, in format 2: a row ends before what the actor took beyond its state, and the shard's own before the time.
void make_old(const std::string& path)
{
    using Values = Multimap<UUID, UTinyInt>;
    const auto store = open_oltp_store(U8String(path), SWMRParams());
    must(store->write([&](auto& txn) {
        txn.set_consistency_point(ConsistencyPoint::YES);
        ApiProfileCtrID<CoreApiProfile> id(1, 0x4d41, 0x4143, 1);
        id.set_type(ApiProfileCtrID<CoreApiProfile>::Type::TYPE1);
        const auto rows = find<Values>(txn, id);
        std::vector<std::pair<UUID, actors::Bytes>> all;
        actors::Bytes buf;
        for (auto cur = ctr::lower_bound(*rows, UUID::make(0, 0)); cur; cur.advance()) {
            const auto bytes = machine::entry_bytes(cur, buf);
            PackReader r(bytes);
            const UUID key = cur.key();
            if (key.hi() == 2) {                    // the shard's own
                (void)r.number();
                PackWriter w;
                w.number(2);
                w.number(r.number());
                all.emplace_back(key, w.out);
            }
            else if (key.hi() >= uint64_t{2} << SHARD_BITS) {
                (void)r.text();
                for (int i = 0; i < 3; i++) (void)r.number();       // done, said, the time
                (void)r.byte();
                for (int i = 0; i < 2; i++) (void)r.number();       // when it wakes, the types seen
                const size_t size = bytes.size() - r.left();
                REQUIRE(r.number() == 0);                           // its state has all that it took
                all.emplace_back(key, actors::Bytes(bytes.begin(), bytes.begin() + ptrdiff_t(size)));
            }
        }
        for (const auto& [key, v]: all) rows->upsert(key, Span<const uint8_t>(v.data(), v.size()));
    }));
    store->close();
}

}

TEST_CASE("a shard of format 2 goes on", "[shard]")
{
    const Dir dir("old");
    size_t waited = 0;
    for (const uint64_t seed: seeds(20)) {
        INFO("seed " << seed);
        std::mt19937_64 dice(seed);
        World world;
        Shard::Settings settings;
        settings.cache_mb = 8;
        settings.queue_bytes = 0;                               // such a shard has no list
        settings.turn = 1 + dice() % 6;
        const std::string path = dir / std::format("shard{}", seed);
        auto shard = must(Shard::open(path, settings, ledgers(world)));
        for (int i = 0; i < 8; i++) world.actors.push_back(must(shard->make("ledger")));
        std::map<uint64_t, uint64_t> sent;
        for (int i = 0; i < 10; i++) {
            for (int n = 0; n < 4; n++) {
                const uint64_t to = world.actors[dice() % 8];
                must(shard->send(to, note(OUTSIDE, ++sent[to], dice() % 6, dice() % 3 ? SEND : SLEEP)));
            }
            must(shard->turn(i));
        }
        must(shard->keep());
        shard.reset();
        make_old(path);
        settings.queue_bytes = list_size(1 + seed % 4);
        for (int opened = 0; opened < 3; opened++) {            // rows of both formats
            shard = must(Shard::open(path, settings, ledgers(world)));
            waited += shard->busy();
            must(shard->turn(20));
            shard.reset();
        }
        shard = must(Shard::open(path, settings, ledgers(world)));
        for (int64_t now = 20; shard->busy() || shard->wake(); ) {
            if (shard->wake()) now = std::max(now, *shard->wake());
            must(shard->turn(now));
        }
        uint64_t out = 0;
        must(shard->outgoing(0, [&](const Shard::Out&) { out++; return true; }));
        check_ledgers(*shard, world, sent, out);
    }
    CHECK(waited > 20);
}

TEST_CASE("a shard of format 4 goes on, and gets a list", "[shard][list]")
{
    const Dir dir("four");
    World world;
    Shard::Settings settings;
    settings.cache_mb = 8;
    settings.queue_bytes = 0;
    settings.turn = 5;
    const std::string path = dir / "shard";
    auto s = must(Shard::open(path, settings, ledgers(world)));
    for (int i = 0; i < 4; i++) world.actors.push_back(must(s->make("ledger")));
    std::map<uint64_t, uint64_t> sent;
    const auto send = [&](int n) {
        for (int i = 0; i < n; i++) {
            const uint64_t to = world.actors[size_t(i) % 4];
            must(s->send(to, note(OUTSIDE, ++sent[to], 0, SEND)));
        }
    };
    send(21);
    must(s->turn(1));
    REQUIRE(s->busy());                                         // entries that were taken, and some that were not
    CHECK(s->stats().listed == 0);
    s.reset();
    without_list(path);
    settings.queue_bytes = 64 << 20;
    for (int i = 0; i < 3; i++) {
        s = must(Shard::open(path, settings, ledgers(world)));
        must(s->check());
        CHECK((s->stats().listed > 0) == (i > 0));
        send(3);
        must(s->turn(2 + i));
        must(s->check());
        CHECK(s->stats().listed > 0);
        s.reset();
    }
    s = must(Shard::open(path, settings, ledgers(world)));
    while (s->busy()) must(s->turn(9));
    must(s->check());
    check_ledgers(*s, world, sent, 0);
    must(s->keep());
    must(s->check());
    CHECK(s->stats().listed == 0);
}

// Idle actors, one that takes nothing, ones that are not in memory: whoever has entries at its beginning does not hold the list (AQ4).
TEST_CASE("the list of what waits stays short", "[shard][list]")
{
    const Dir dir("list");
    for (const auto& [log, keep]: {std::pair(false, 1 << 30), {true, 1 << 30}, {false, 12}}) {
        INFO("log " << log << ", a state after " << keep << " entries");
        World world;
        bool ill = false;
        const Maker maker = [&](std::string_view type, uint64_t actor) -> Expected<std::unique_ptr<Body>> {
            if (ill && actor == world.actors[0]) return make_error(ErrorCode::UNSUPPORTED, "the type `{}` is of another version", type);
            return std::make_unique<Ledger>(world, actor);
        };
        Shard::Settings settings;
        settings.cache_mb = 8;
        settings.durable = false;
        settings.log = log;
        settings.keep_entries = uint64_t(keep);
        settings.keep_bytes = 1 << 30;
        settings.queue_bytes = 60'000;
        settings.turn = 150;
        const std::string path = dir / std::format("shard{}-{}", log, keep);
        auto s = must(Shard::open(path, settings, maker));
        for (int i = 0; i < 300; i++) world.actors.push_back(must(s->make("ledger")));
        must(s->turn(0));
        std::mt19937_64 dice(7);
        std::map<uint64_t, uint64_t> sent;
        uint64_t longest = 0, aside = 0, states = 0, most_states = 0;
        for (int i = 1; i <= 600; i++) {
            // To some much more often than to others, now and then more than a turn takes.
            for (uint64_t n = i % 50 ? 100 : 1000; n > 0; n--) {
                const uint64_t to = world.actors[i % 50 ? std::min(dice() % 300, dice() % 300) : 1 + dice() % 2];
                must(s->send(to, note(OUTSIDE, ++sent[to], 0, SEND)));
            }
            const uint64_t before = s->stats().states;
            must(s->turn(i));
            if (keep > 12) most_states = std::max(most_states, s->stats().states - before);
            // A turn of 1000 messages alone is longer than twice the limit, and it takes some turns till that is gone.
            if (i % 50 >= 15) longest = std::max(longest, s->stats().listed);
            if (i % 10 == 0) must(s->check());
            if (i % 120 == 0) {
                aside += s->stats().aside;
                states += s->stats().states;
                s.reset();
                ill = i == 120 || i == 240;
                s = must(Shard::open(path, settings, maker));
                must(s->check());
            }
        }
        CAPTURE(longest, aside, states, most_states);
        CHECK(longest > 60'000);
        CHECK(longest < 120'000);
        CHECK(aside > 100);
        CHECK(states > 300);
        CHECK(most_states <= 1000 / 16 + 16);
        while (s->busy()) must(s->turn(1000));
        CHECK(s->stuck().empty());
        check_ledgers(*s, world, sent, 0);
    }
}

// Turns to which nothing comes write rows still, and those are in the list too (AQ4).
TEST_CASE("the list stays short when nothing comes", "[shard][list]")
{
    const Dir dir("rows");
    World world;
    Shard::Settings settings;
    settings.cache_mb = 8;
    settings.durable = false;
    settings.queue_bytes = 20'000;
    settings.keep_entries = 1 << 30;
    settings.keep_bytes = 1 << 30;
    settings.turn = 1;
    const std::string path = dir / "shard";
    auto s = must(Shard::open(path, settings, ledgers(world)));
    for (int i = 0; i < 2; i++) world.actors.push_back(must(s->make("ledger")));
    std::map<uint64_t, uint64_t> sent;
    const auto send = [&](uint64_t to) { must(s->send(to, note(OUTSIDE, ++sent[to], 0, SEND))); };
    send(world.actors[0]);
    must(s->turn(0));
    for (int i = 0; i < 2000; i++) send(world.actors[1]);
    uint64_t longest = 0;
    for (int i = 1; s->busy(); i++) {
        must(s->turn(i));
        if (i > 200) longest = std::max(longest, s->stats().listed);
        if (i % 100 == 0) must(s->check());
    }
    CAPTURE(longest);
    CHECK(longest > 0);
    CHECK(longest < 40'000);
    s.reset();
    s = must(Shard::open(path, settings, ledgers(world)));
    must(s->check());
    while (s->busy()) must(s->turn(9999));
    check_ledgers(*s, world, sent, 0);
}

// The rows in the list are in memory too, so an actor that leaves the memory takes its own out of it, a changed one or not.
TEST_CASE("the list has no rows of actors that left the memory", "[shard][list]")
{
    const Dir dir("left");
    for (const uint64_t entries: {1, 1000}) {
        INFO("a state after " << entries);
        World world;
        Shard::Settings settings;
        settings.cache_mb = 8;
        settings.loaded = 4;
        settings.stays = {};
        settings.keep_entries = entries;
        auto s = must(Shard::open(dir / std::format("shard{}", entries), settings, ledgers(world)));
        for (int i = 0; i < 40; i++) world.actors.push_back(must(s->make("ledger")));
        std::map<uint64_t, uint64_t> sent;
        for (int i = 0; i < 40; i++) {
            must(s->send(world.actors[i], note(OUTSIDE, ++sent[world.actors[i]], 0, SEND)));
            must(s->turn(1 + i));
            must(s->check());
        }
        for (int i = 0; i < 5; i++) must(s->turn(1000 + i));
        CHECK(s->stats().loaded <= 5);
        must(s->keep());
        must(s->check());
        CHECK(s->stats().listed == 0);
        check_ledgers(*s, world, sent, 0);
    }
}

TEST_CASE("an actor under the number of one that went gets nothing of it", "[shard][list]")
{
    const Dir dir("remade");
    for (const uint64_t size: {uint64_t{0}, uint64_t{1}, uint64_t{64 << 20}}) {
        INFO("size " << size);
        World world;
        Shard::Settings settings;
        settings.cache_mb = 8;
        settings.queue_bytes = size;
        const std::string path = dir / std::format("shard{}", size);
        auto s = must(Shard::open(path, settings, ledgers(world)));
        for (int i = 0; i < 2; i++) world.actors.push_back(must(s->make("ledger")));
        const auto [a, b] = std::pair{world.actors[0], world.actors[1]};
        std::map<uint64_t, uint64_t> sent;
        const auto send = [&](uint64_t to) { must(s->send(to, note(OUTSIDE, ++sent[to], 0, SEND))); };
        const auto again = [&] {
            must(s->check());
            s.reset();
            s = must(Shard::open(path, settings, ledgers(world)));
            must(s->check());
        };
        for (int round = 0; round < 3; round++) {
            send(b);                                            // it holds what comes after
            for (int i = 0; i < 5; i++) send(a);
            must(s->turn(1));
            if (round) again();
            must(s->unmake(a));
            if (round == 2) send(b);
            must(s->turn(2));
            again();
            must(s->make("ledger", a));
            sent[a] = 0;
            for (int i = 0; i < 2 + round; i++) send(a);
            must(s->turn(3));
            again();
            CHECK_THAT(told(*s, a), ContainsSubstring(std::format("<0:{}", 2 + round)));
        }
        check_ledgers(*s, world, sent, 0);
    }
}

// Whoever numbers its calls: one that comes twice is known, and its answer, whatever happens to the shard in between.
TEST_CASE("calls by numbers", "[shard]")
{
    using Call = Shard::Call;
    const Dir dir("numbers");
    for (const bool log: {false, true}) {
        INFO("log " << log);
        World world;
        Shard::Settings settings;
        settings.cache_mb = 8;
        settings.log = log;
        settings.callers_kept = std::chrono::milliseconds(100);
        const std::string path = dir / std::format("shard{}", log);
        auto s = must(Shard::open(path, settings, ledgers(world)));
        const auto again = [&] {
            s.reset();
            s = must(Shard::open(path, settings, ledgers(world)));
        };
        CHECK(s->call(1, 1) == Call::UNKNOWN);
        const uint64_t one = s->new_caller(), two = s->new_caller();
        CHECK(one != two);
        CHECK(s->call(one, 1) == Call::NEXT);
        CHECK(s->call(one, 2) == Call::EARLY);
        CHECK(s->busy());
        must(s->turn(1000));
        again();
        CHECK(s->callers().size() == 2);
        s->called(one, 1, 0, {'a'});
        s->called(one, 2, 0, {});
        s->called(one, 3, 0, {'c'});
        s->called(one, 5, 0, {'x'});            // not the next one: nothing
        s->called(two + 1000, 1, 0, {'x'});
        CHECK(s->call(one, 3) == Call::WAITS);
        CHECK(s->call(one, 4) == Call::NEXT);
        CHECK(s->call(two, 1) == Call::NEXT);
        const auto text = [&](uint64_t caller, uint64_t number) {
            const auto a = s->answer(caller, number);
            return std::string(a.begin(), a.end());
        };
        must(s->turn(1010));
        for (int i = 0; i < 2; i++) {
            CHECK(s->call(one, 1) == Call::DONE);
            CHECK(s->call(one, 3) == Call::DONE);
            CHECK(s->call(one, 4) == Call::NEXT);
            CHECK(text(one, 1) + "," + text(one, 2) + "," + text(one, 3) + "," + text(one, 4) + "," + text(two, 1) == "a,,c,,");
            again();
        }
        s->called(one, 4, 1, {'d'});            // it has the first one
        must(s->turn(1100));
        again();
        CHECK(text(one, 1) + "," + text(one, 3) + "," + text(one, 4) == ",c,d");
        CHECK(s->call(one, 1) == Call::DONE);
        s->called(one, 5, 99, {'e'});           // more than there are
        s->called(one, 6, 2, {});               // less than it said before
        must(s->turn(1100));
        CHECK(text(one, 4) + "," + text(one, 5) == ",e");
        CHECK(s->callers() == std::vector<std::string>{std::format("{}: 6 4 1100 5=e", one), std::format("{}: 0 0 1000", two)});
        // The second one was silent for longer than it may. The time alone makes no turn.
        CHECK_FALSE(s->busy());
        must(s->turn(1101));
        CHECK(s->call(two, 1) == Call::NEXT);
        CHECK(s->callers().size() == 2);
        s->called(one, 7, 6, {});
        must(s->turn(1101));
        CHECK(s->call(two, 1) == Call::UNKNOWN);
        again();
        CHECK(s->callers() == std::vector<std::string>{std::format("{}: 7 6 1101", one)});
        const uint64_t three = s->new_caller();
        CHECK(three > two);
        // One that is not in a turn is not there.
        again();
        CHECK(s->call(three, 1) == Call::UNKNOWN);
    }
}

// Format 3 is the one before callers.
TEST_CASE("a shard of format 3 goes on, and one of a later format does not", "[shard]")
{
    const Dir dir("three");
    for (const bool log: {false, true}) {
        INFO("log " << log);
        World world;
        Shard::Settings settings;
        settings.cache_mb = 8;
        settings.log = log;
        const std::string path = dir / std::format("shard{}", log);
        auto s = must(Shard::open(path, settings, ledgers(world)));
        const uint64_t a = must(s->make("ledger"));
        must(s->send(a, note(OUTSIDE, 1, 0, SEND)));
        must(s->turn(1000));
        must(s->keep());
        s.reset();
        const auto set_format = [&](uint8_t from, uint8_t to) {
            using Values = Multimap<UUID, UTinyInt>;
            const auto store = open_oltp_store(U8String(path), SWMRParams());
            must(store->write([&](auto& txn) {
                txn.set_consistency_point(ConsistencyPoint::YES);
                ApiProfileCtrID<CoreApiProfile> id(1, 0x4d41, 0x4143, 1);
                id.set_type(ApiProfileCtrID<CoreApiProfile>::Type::TYPE1);
                const auto rows = find<Values>(txn, id);
                actors::Bytes buf, own;
                {
                    const auto cur = ctr::lower_bound(*rows, UUID::make(2, 0));
                    REQUIRE(cur);
                    const auto bytes = machine::entry_bytes(cur, buf);
                    own.assign(bytes.begin(), bytes.end());
                }
                REQUIRE(own[0] == from);
                own[0] = to;
                rows->upsert(UUID::make(2, 0), Span<const uint8_t>(own.data(), own.size()));
            }));
            store->close();
        };
        set_format(6, 5);
        s = must(Shard::open(path, settings, ledgers(world)));
        CHECK(must(s->type(a)) == "ledger");
        must(s->check());
        s.reset();
        set_format(5, 3);
        s = must(Shard::open(path, settings, ledgers(world)));
        CHECK(s->callers().empty());
        CHECK(s->logged() == log);
        CHECK(must(s->type(a)) == "ledger");
        (void)s->new_caller();
        must(s->turn(1001));
        must(s->keep());
        s.reset();
        set_format(6, 7);
        CHECK_THAT(message_of(Shard::open(path, settings, ledgers(world))), ContainsSubstring("was written in format 7, and this version of the program knows 6"));
    }
}
