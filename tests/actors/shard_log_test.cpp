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

// A shard with a log (docs/shard-log-design.md, 9) under losses of power, beside one without that does the same.

#include <memoria/actors/shard.hpp>

#include <memoria/core/error_adapters.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "../../dsl-engine/actors/lib/turn_log.hpp"

#include "power_cut_disk.hpp"
#include "seeds.hpp"
#include "teller.hpp"

#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <thread>

#include <unistd.h>

using namespace memoria;
using namespace memoria::actors;
using Catch::Matchers::ContainsSubstring;
using circuit::PackReader;
using circuit::PackWriter;
using test::Disk;
using test::Raw;
using test::Teller;
namespace fs = std::filesystem;

namespace {

constexpr uint64_t MB = 1 << 20;

template <typename T>
T must(Expected<T> v)
{
    if (!v) FAIL(v.error().message());
    if constexpr (!std::is_void_v<T>) return std::move(*v);
}
template <typename T>
std::string message_of(const Expected<T>& v) { return v ? std::string("no error") : std::string(v.error().message()); }

// The disks of a shard's store and of its log, which lose their power together.
struct Power {
    std::unique_ptr<Disk> disks[2];
    uint64_t operations{}, cut_at{};

    Power() { for (auto& d: disks) d = std::make_unique<Disk>(Raw(4 * MB, 0)); }
    Power(const Power& p) { for (int i = 0; i < 2; i++) disks[i] = std::make_unique<Disk>(*p.disks[i]); }

    bool cut() const { return disks[0]->cut || disks[1]->cut; }
    // What is there when it is back: each write that was not flushed or not, as `kept` says.
    void back(const std::function<bool()>& kept)
    {
        for (auto& d: disks) {
            std::vector<char> k(d->pending.size());
            for (char& c: k) c = kept();
            d = std::make_unique<Disk>(d->after(k));
        }
        cut_at = 0;
    }
};

class Wired final: public store::BlockDevice {
    Power& p_;
    Disk& d_;
    Disk& other_;
    test::DiskDevice on_;

    template <typename Fn>
    Expected<void> op(Fn&& fn)
    {
        if (++p_.operations == p_.cut_at) d_.cut_at = d_.operations + 1;
        auto st = fn();
        other_.cut = other_.cut || d_.cut;
        return st;
    }

public:
    Wired(Power& p, int i): p_(p), d_(*p.disks[i]), other_(*p.disks[1 - i]), on_(d_) {}

    size_t alignment() const noexcept override { return on_.alignment(); }
    uint64_t size() const noexcept override { return on_.size(); }
    std::string describe() const override { return "disk"; }
    Expected<void> read(uint64_t pos, std::span<uint8_t> out) override { return on_.read(pos, out); }
    Expected<void> write(uint64_t pos, std::span<const uint8_t> in) override { return op([&] { return on_.write(pos, in); }); }
    Expected<void> barrier() override { return op([&] { return on_.barrier(); }); }
    Expected<void> grow(uint64_t size) override { return op([&] { return on_.grow(size); }); }
};

Expected<std::unique_ptr<Shard>> open(Power& p, bool fresh, Shard::Settings settings, const Maker& maker)
{
    settings.log = true;
    return Shard::open(std::make_unique<Wired>(p, 0), fresh, settings, maker, std::make_unique<Wired>(p, 1));
}

struct Flushes {
    explicit Flushes(bool one) { ::setenv("MEMORIA_SWMR_SINGLE_FLUSH", one ? "1" : "0", 1); }
    ~Flushes() { ::unsetenv("MEMORIA_SWMR_SINGLE_FLUSH"); }
};

actors::Bytes note(uint64_t hops, uint64_t is)
{
    PackWriter w;
    w.number(hops);
    w.number(is);
    return std::move(w.out);
}

// All that others may have seen of a shard from the outgoing message after `out` and the refused one after `bad` on.
struct Seen {
    std::map<uint64_t, std::string> out, bad;
    bool operator==(const Seen&) const = default;
};
Seen seen(Shard& s, uint64_t out, uint64_t bad)
{
    Seen l;
    must(s.outgoing(out, [&](const Shard::Out& o) {
        std::string t;
        if (o.to == OUTSIDE && o.from != OUTSIDE) {
            PackReader r(o.bytes);
            const uint64_t entry = r.number(), at = r.fixed(), hash = r.fixed();
            t = std::format("entry {} at {}, {:x} {}", entry, at, hash, r.text());
        }
        l.out[o.number] = std::format("{} to {} `{}` {}", o.from, o.to, o.type, t);
        return true;
    }));
    must(s.refused([&](const Shard::Refused& r) {
        if (r.number > bad) l.bad[r.number] = std::format("{}.{} at {}: {}, {} bytes", r.actor, r.entry, r.time, r.why, r.bytes.size());
        return true;
    }));
    return l;
}

std::string difference(const Seen& x, const Seen& y)
{
    std::string r;
    for (const auto& [name, l, m]: {std::tuple("out", &x.out, &y.out), std::tuple("refused", &x.bad, &y.bad)}) {
        for (const auto& [n, t]: *l) if (!m->contains(n) || m->at(n) != t) r += std::format("{} {}: {} | {}\n", name, n, t, m->contains(n) ? m->at(n) : "-");
        for (const auto& [n, t]: *m) if (!l->contains(n)) r += std::format("{} {}: - | {}\n", name, n, t);
    }
    return r.substr(0, 1500);
}

using CallFn = std::function<std::string(Shard&)>;

// What the world does to a shard in one round.
struct Play {
    std::mt19937_64 dice;
    std::vector<uint64_t> all;
    // Whom actors send to: the first ones, and one of another shard. Always the same.
    std::vector<uint64_t> friends{0, 0, 0, 0, 0, actor_of(5, 200'000)};
    uint64_t out{}, bad{};                                      // taken, and forgotten
    uint64_t version{1}, linked{};
    int64_t now{1};

    explicit Play(uint64_t seed): dice(seed) {}
    uint64_t pick(uint64_t n) { return dice() % n; }

    void make(std::vector<CallFn>& calls, uint64_t v)
    {
        const size_t at = all.size();
        all.push_back(OUTSIDE);
        calls.push_back([this, at, v](Shard& s) {
            all[at] = must(s.make(std::format("t@{}", v)));
            if (at < 5) friends[at] = all[at];
            return std::to_string(all[at]);
        });
    }
    std::vector<CallFn> round()
    {
        std::vector<CallFn> calls;
        now += int64_t(pick(4));
        if (out && pick(3) == 0) calls.push_back([n = out - pick(2)](Shard& s) { s.taken(n); return ""; });
        if (bad && pick(3) == 0) calls.push_back([n = bad - pick(2)](Shard& s) { s.forget_refused(n); return ""; });
        for (uint64_t n = pick(8); n; n--) {
            const uint64_t to = all[pick(all.size())];
            switch (pick(20)) {
            case 0: {
                const std::string type = std::format("t@{}", ++version);
                calls.push_back([type](Shard& s) { s.follow(type); return ""; });
                break;
            }
            case 1:
                make(calls, 1 + pick(version));
                break;
            case 2:
                calls.push_back([to](Shard& s) { return message_of(s.unmake(to)); });
                break;
            case 3:
                calls.push_back([](Shard& s) { return std::to_string(s.forward(77, {1, 2}, "t@1")); });
                break;
            case 4:
                calls.push_back([now = now](Shard& s) { s.lose(5, now, "lost", {}); return ""; });
                break;
            case 5: {
                // From another shard: once more, or a new one, for an actor that is there or is to be made or can't be.
                const uint64_t number = linked + pick(2), is = pick(3);
                linked = number;
                const auto bytes = note(pick(3), 1 + pick(11));
                calls.push_back([=](Shard& s) {
                    const uint64_t one = is ? s.reserve(2) : to;
                    return std::format("{} {}", one, must(s.receive(3, number, one, bytes, is == 0 ? "" : is == 1 ? "t@1" : "x@1")));
                });
                break;
            }
            case 6:
                calls.push_back([to](Shard& s) { return message_of(s.bring(to)); });
                break;
            default:
                calls.push_back([to, bytes = note(pick(4), pick(12))](Shard& s) { return message_of(s.send(to, bytes)); });
            }
        }
        return calls;
    }
};

}

// SL1, SL2, SL4: a shard with a log loses its power at any operation, and one without a log does all its turns once. What a step does is refused now
// and then by chance, as when it takes too long; the second one hears of it.
TEST_CASE("a shard with a log does what one without does, whatever is cut (SL1, SL2, SL4)", "[shard][log]")
{
    size_t cuts = 0, done = 0, not_done = 0, at_open = 0, run_again = 0, outcomes = 0, points = 0, slow = 0, refused = 0, torn = 0;
    uint64_t most_logged = 0;
    for (const uint64_t seed: seeds(60))
    {
        INFO("seed " << seed);
        const Flushes flushes(seed % 3 != 0);
        Play play(seed);
        const auto pick = [&](uint64_t n) { return play.pick(n); };
        std::mt19937_64 luck(seed * 7 + 1);

        // By actor and entry: whether the first shard refused it when it last ran it.
        std::map<std::pair<uint64_t, uint64_t>, bool> too_slow;
        const uint64_t often = 5 + pick(40);
        const Teller::Machine first{[&](uint64_t actor, const Entry& e) -> Expected<void> {
            const bool is = !e.again && luck() % often == 0;
            too_slow[{actor, e.number}] = is;
            if (!is) return {};
            slow++;
            return make_error(ErrorCode::REFUSED, "too slow at {}", e.time);
        }, {}};
        const Teller::Machine second{[&](uint64_t actor, const Entry& e) -> Expected<void> {
            const auto it = too_slow.find({actor, e.number});
            REQUIRE(it != too_slow.end());
            if (!it->second) return {};
            return make_error(ErrorCode::REFUSED, "too slow at {}", e.time);
        }, {}};
        const auto maker = [&](const Teller::Machine& m) -> Maker {
            return [&](std::string_view type, uint64_t actor) -> Expected<std::unique_ptr<Body>> {
                if (type[0] == 'x') return make_error(ErrorCode::INVALID_ARGUMENT, "no type {}", type);
                return std::make_unique<Teller>(play.friends, actor, type, &m);
            };
        };
        Shard::Settings one, two;
        one.cache_mb = two.cache_mb = 8;
        two.durable = false;
        const auto others = [&] {
            one.turn = two.turn = 1 + pick(seed % 3 ? 40 : 300);
            one.follow = two.follow = 1 + pick(4);
            one.refused_kept = two.refused_kept = pick(2) * 5;
            one.shards = two.shards = 4 + pick(2) * 4;
            // What no actor sees.
            one.keep_entries = 1 + pick(6);
            one.loaded = pick(6);
            one.point_bytes = pick(3) ? 1 + pick(2000) : 16 * MB;
        };
        others();
        store::RamDevice ram(4 * MB);
        Power power;
        auto a = must(open(power, true, one, maker(first)));
        const auto dir = fs::temp_directory_path() / std::format("memoria-actors-log-{}-{}", ::getpid(), seed);
        auto b = must(Shard::open(dir.string(), two, maker(second)));
        CHECK(a->logged());
        CHECK_FALSE(b->logged());

        two.shards = one.shards;
        const auto same = [&] {
            const Seen x = seen(*a, 0, 0), y = seen(*b, 0, 0);
            if (x != y) FAIL(difference(x, y));
            REQUIRE(a->wake() == b->wake());
            REQUIRE(a->types() == b->types());
            REQUIRE(a->told() == b->told());
            REQUIRE(a->following() == b->following());
            REQUIRE(a->received(3) == b->received(3));
            REQUIRE(a->stuck().empty());
            return x;
        };
        std::vector<CallFn> calls;
        for (int i = 0; i < 6; i++) play.make(calls, 1);
        for (int round = 0; round < 40; round++)
        {
            INFO("round " << round);
            // In the last rounds nobody cuts.
            if (round && pick(3)) power.cut_at = power.operations + 1 + pick(pick(2) ? 6 : 60);
            const uint64_t mark = a->forward(99, {});
            CHECK((round == 0 || mark == play.out + 1));
            std::vector<std::string> told;
            for (const auto& c: calls) told.push_back(c(*a));
            bool is_done = false;
            const auto did = a->turn(play.now);
            if (did) {
                is_done = true;
                if (!power.cut() && pick(6) == 0) (void)a->look(play.all[pick(play.all.size())], [](Body&) {});
                if (!power.cut() && pick(5) == 0) (void)a->keep();
            }
            else {
                REQUIRE(power.cut());
                CHECK(a->broken() != "");
                CHECK_THAT(message_of(a->turn(play.now)), ContainsSubstring("has to be opened again"));
                CHECK_THAT(message_of(a->send(play.all[0], {})), ContainsSubstring("has to be opened again"));
            }
            const bool opens = power.cut() || pick(8) == 0;
            if (opens)
            {
                run_again += a->stats().run_again;
                outcomes += a->stats().outcomes;
                points += a->stats().points;
                const uint64_t last = a->last();
                if (is_done) CHECK(last >= a->tried());
                a.reset();
                others();
                bool was_cut = false;
                while (true) {
                    if (power.cut()) {
                        cuts++;
                        was_cut = true;
                        power.back([&] { return pick(3) != 0; });
                    }
                    power.cut_at = pick(4) ? 0 : power.operations + 1 + pick(20);
                    auto again = open(power, false, one, maker(first));
                    if (again) {
                        a = std::move(*again);
                        // After a cut nobody knows whether the write under way had been confirmed.
                        if (!was_cut) CHECK(a->loss() == "");
                        torn += a->loss() != "";
                        // What the log was known to have it has.
                        CHECK(a->has(last));
                        CHECK(a->last() >= last);
                        CHECK_FALSE(a->has(a->last() + 1));
                        break;
                    }
                    INFO(again.error().message());
                    REQUIRE(power.cut());
                    at_open++;
                }
                const auto now = seen(*a, 0, 0).out;
                const bool there = now.contains(mark);
                if (is_done) REQUIRE(there);                // it returned
                is_done = there;
                (is_done ? done : not_done)++;
            }
            const auto twice = [&](Shard& s) {
                CHECK(s.forward(99, {}) == mark);
                for (size_t i = 0; i < calls.size(); i++) REQUIRE(calls[i](s) == told[i]);
            };
            if (opens && !is_done) {
                b.reset();
                b = must(Shard::open(dir.string(), two, maker(second)));
                power.cut_at = 0;
                twice(*a);
                must(a->turn(play.now));
            }
            twice(*b);
            must(b->turn(play.now));
            if (opens && is_done) {
                b.reset();
                b = must(Shard::open(dir.string(), two, maker(second)));
            }
            if (power.cut()) {                              // at the open, after all of it
                round--;
                calls.clear();
                continue;
            }
            const Seen x = same();
            most_logged = std::max(most_logged, a->stats().logged);
            if (!x.out.empty()) play.out = x.out.rbegin()->first;
            if (!x.bad.empty()) play.bad = x.bad.rbegin()->first;
            calls = play.round();
        }
        refused += b->stats().refused;
        run_again += a->stats().run_again;
        outcomes += a->stats().outcomes;
        points += a->stats().points;
        for (const uint64_t n: play.all) {
            std::string l[2];
            for (int i = 0; i < 2; i++) {
                (void)(i ? *b : *a).look(n, [&](Body& x) { const auto& t = static_cast<Teller&>(x); l[i] = std::format("{} {} {}", t.type, t.hash, t.alarm.value_or(-1)); });
            }
            CHECK(l[0] == l[1]);
        }
        a.reset();
        b.reset();
        fs::remove(dir);
    }
    if (std::getenv("MEMORIA_TEST_SEED")) return;
    CAPTURE(cuts, done, not_done, at_open, run_again, outcomes, points, slow, refused, torn, most_logged);
    CHECK(most_logged < 400);
    CHECK(cuts > 300);
    CHECK(done > 100);
    CHECK(not_done > 100);
    CHECK(at_open > 20);
    CHECK(run_again > 500);
    CHECK(outcomes > 200);
    CHECK(points > 300);
    CHECK(slow > 200);
    CHECK(refused > 100);
}

// SL2, SL4: what others have seen stays, also of a shard where actors stop because their state can't be read. A copy of its disks, opened with another
// memory, says the same. In the end each entry was taken once, or refused.
TEST_CASE("what a shard with a log has told stays, also when actors stop (SL2, SL4)", "[shard][log]")
{
    size_t cuts = 0, copies = 0, stopped = 0, run_again = 0, differed = 0, kept = 0;
    for (const uint64_t seed: seeds(40))
    {
        INFO("seed " << seed);
        const Flushes flushes(seed % 3 != 0);
        Play play(seed);
        const auto pick = [&](uint64_t n) { return play.pick(n); };
        std::mt19937_64 luck(seed * 5 + 2);
        bool ill = false;
        const Teller::Machine machine{
            [&](uint64_t, const Entry& e) -> Expected<void> {
                return ill && !e.again && luck() % 30 == 0 ? make_error(ErrorCode::REFUSED, "too slow") : Expected<void>{};
            },
            [&](uint64_t actor) -> Expected<void> {
                return ill && luck() % 12 == 0 ? make_error(ErrorCode::IO, "the state of {} is not read", actor) : Expected<void>{};
            }};
        const Maker maker = [&](std::string_view type, uint64_t actor) -> Expected<std::unique_ptr<Body>> {
            if (type[0] == 'x') return make_error(ErrorCode::INVALID_ARGUMENT, "no type {}", type);
            return std::make_unique<Teller>(play.friends, actor, type, &machine);
        };
        Shard::Settings settings;
        settings.cache_mb = 8;
        const auto others = [&] {
            settings.turn = 1 + pick(60);
            settings.follow = 1 + pick(4);
            settings.keep_entries = 1 + pick(6);
            settings.loaded = pick(4);
            settings.point_bytes = pick(3) ? 1 + pick(4000) : 16 * MB;
        };
        others();
        Power power;
        auto a = must(open(power, true, settings, maker));
        std::vector<CallFn> calls;
        for (int i = 0; i < 6; i++) play.make(calls, 1);
        Seen told;
        const auto rest = [&](Shard& s) {
            for (int i = 0; s.busy() || s.wake(); i++) {
                REQUIRE(i < 10'000);
                must(s.turn(s.busy() ? play.now : std::max(play.now, *s.wake())));
            }
        };
        const auto has_told = [&](Shard& s, bool all) {
            const Seen now = seen(s, 0, 0);
            for (const auto& [x, y]: {std::pair(&told.out, &now.out), std::pair(&told.bad, &now.bad)}) {
                if (all) REQUIRE(*x == *y);
                for (const auto& [n, t]: *x) {
                    REQUIRE(y->contains(n));
                    REQUIRE(y->at(n) == t);
                }
            }
        };
        for (int round = 0; round < 50; round++)
        {
            INFO("round " << round);
            if (round && pick(4) == 0) power.cut_at = power.operations + 1 + pick(40);
            for (const auto& c: calls) (void)c(*a);
            ill = round > 0;
            if (a->turn(play.now)) {
                told = seen(*a, 0, 0);
                stopped += a->stuck().size();
                if (!power.cut() && pick(4) == 0) kept += bool(a->keep());
            }
            else {
                REQUIRE(power.cut());
            }
            ill = false;
            if (!power.cut() && pick(4) == 0) {
                const std::vector<uint64_t> friends = play.friends;
                Power other(power);
                other.back([&] { return pick(4) != 0; });
                Shard::Settings s = settings;
                s.keep_entries = 1 + pick(6);
                s.loaded = pick(4);
                s.turn = 1 + pick(60);
                auto c = must(open(other, false, s, maker));
                has_told(*c, true);
                rest(*c);
                CHECK(c->stuck().empty());
                has_told(*c, false);
                copies++;
            }
            if (power.cut() || pick(8) == 0) {
                a.reset();
                others();
                if (power.cut()) {
                    cuts++;
                    power.back([&] { return pick(3) != 0; });
                }
                power.cut_at = 0;
                // A state that is not read now was read in the first run, or nobody knows: the shard does not open.
                ill = pick(3) == 0;
                auto again = open(power, false, settings, maker);
                if (!again) {
                    CHECK(ill);
                    CHECK_THAT(message_of(again), ContainsSubstring("the log's entry") && ContainsSubstring("is not read"));
                    differed++;
                    ill = false;
                    again = open(power, false, settings, maker);
                }
                ill = false;
                a = must(std::move(again));
                run_again += a->stats().run_again;
                has_told(*a, false);
                told = seen(*a, 0, 0);
            }
            calls = play.round();
        }
        // Healed, all of them go on where they were.
        a.reset();
        if (power.cut()) power.back([] { return true; });
        power.cut_at = 0;
        a = must(open(power, false, settings, maker));
        rest(*a);
        CHECK(a->stuck().empty());
        has_told(*a, false);
        std::map<uint64_t, std::set<uint64_t>> had;
        must(a->outgoing(0, [&](const Shard::Out& o) {
            if (o.to != OUTSIDE || o.from == OUTSIDE) return true;
            PackReader r(o.bytes);
            const uint64_t entry = r.number();
            auto& h = had[o.from];
            CHECK((h.empty() || *h.rbegin() < entry));
            h.insert(entry);
            return true;
        }));
        must(a->refused([&](const Shard::Refused& r) {
            if (r.entry) CHECK(had[r.actor].insert(r.entry).second);
            return true;
        }));
        for (const auto& [n, h]: had) CHECK(*h.rbegin() == h.size());
    }
    if (std::getenv("MEMORIA_TEST_SEED")) return;
    CAPTURE(cuts, copies, stopped, run_again, differed, kept);
    CHECK(cuts > 100);
    CHECK(copies > 100);
    CHECK(stopped > 100);
    CHECK(run_again > 500);
    CHECK(differed > 10);
    CHECK(kept > 50);
}

namespace {

struct Files {
    fs::path path = fs::temp_directory_path() / std::format("memoria-actors-log-{}", ::getpid());
    Files() { gone(); }
    ~Files() { gone(); }
    std::string store() const { return path.string(); }
    std::string log() const { return path.string() + ".log"; }
    void gone() const { fs::remove(store()); fs::remove(log()); }
};

}

TEST_CASE("the files of a shard with a log", "[shard][log]")
{
    const Files files;
    std::vector<uint64_t> all{OUTSIDE};
    const Maker maker = [&](std::string_view type, uint64_t actor) { return Expected<std::unique_ptr<Body>>(std::make_unique<Teller>(all, actor, type)); };
    Shard::Settings with, without;
    with.log = true;
    with.cache_mb = without.cache_mb = 8;
    const auto some = [&](Shard& s) {
        if (!all[0]) all[0] = must(s.make("t@1"));
        must(s.send(all[0], note(0, 5)));
        must(s.turn(1));
        return seen(s, 0, 0);
    };

    SECTION("a shard keeps its log, whatever the settings say") {
        const Seen was = some(*must(Shard::open(files.store(), with, maker)));
        CHECK(fs::exists(files.log()));
        auto s = must(Shard::open(files.store(), without, maker));
        CHECK(s->logged());
        CHECK(seen(*s, 0, 0) == was);
        CHECK(some(*s).out.size() == 2);
    }
    SECTION("one without a log gets none") {
        some(*must(Shard::open(files.store(), without, maker)));
        auto s = must(Shard::open(files.store(), with, maker));
        CHECK_FALSE(s->logged());
        CHECK_FALSE(fs::exists(files.log()));
        CHECK(some(*s).out.size() == 2);
        CHECK(s->broken().empty());
    }
    SECTION("a log that is gone") {
        some(*must(Shard::open(files.store(), with, maker)));
        fs::remove(files.log());
        CHECK_FALSE(Shard::open(files.store(), with, maker));
        CHECK_FALSE(fs::exists(files.log()));               // nobody makes another one
    }
    SECTION("a device for it") {
        CHECK_THAT(message_of(Shard::open(std::make_unique<store::RamDevice>(4 * MB), true, with, maker)), ContainsSubstring("needs a device for it"));
        Power power;
        must(open(power, true, with, maker));
        CHECK_THAT(message_of(Shard::open(std::make_unique<Wired>(power, 0), false, without, maker)), ContainsSubstring("has a log, and is opened without it"));
    }
}

// A cut while the shard is made: the next open makes what is missing.
TEST_CASE("a shard with a log whose making was cut", "[shard][log]")
{
    std::vector<uint64_t> all{OUTSIDE};
    const Maker maker = [&](std::string_view type, uint64_t actor) { return Expected<std::unique_ptr<Body>>(std::make_unique<Teller>(all, actor, type)); };
    Shard::Settings settings;
    settings.cache_mb = 8;
    std::mt19937_64 dice(5);
    size_t made = 0, not_made = 0;
    for (uint64_t cut = 1;; cut++) {
        INFO("cut at " << cut);
        Power power;
        power.cut_at = cut;
        { (void)open(power, true, settings, maker); }
        if (!power.cut()) break;
        power.back([&] { return dice() % 3 != 0; });
        auto s = open(power, false, settings, maker);
        if (!s) {                                           // there is no store yet: whoever has the device makes it
            not_made++;
            s = open(power, true, settings, maker);
        }
        else made++;
        auto shard = must(std::move(s));
        all[0] = must(shard->make("t@1"));
        must(shard->send(all[0], note(0, 5)));
        must(shard->turn(1));
        shard.reset();
        shard = must(open(power, false, settings, maker));
        CHECK(seen(*shard, 0, 0).out.size() == 1);
    }
    CHECK(made > 5);
    CHECK(not_made > 0);
}

TEST_CASE("a turn is one flush of the log, and the store writes at a point only", "[shard][log]")
{
    std::vector<uint64_t> all{OUTSIDE};
    bool refuses = false;
    const Teller::Machine machine{[&](uint64_t, const Entry&) { return refuses ? make_error(ErrorCode::REFUSED, "it takes too long") : Expected<void>{}; }, {}};
    const Maker maker = [&](std::string_view type, uint64_t actor) { return Expected<std::unique_ptr<Body>>(std::make_unique<Teller>(all, actor, type, &machine)); };
    Shard::Settings settings;
    settings.cache_mb = 8;
    Power power;
    auto s = must(open(power, true, settings, maker));
    all[0] = must(s->make("t@1"));
    must(s->turn(1));
    const auto one = [&] {
        const uint64_t log = power.disks[1]->barriers;
        must(s->send(all[0], note(0, 5)));
        must(s->turn(1));
        return power.disks[1]->barriers - log;
    };
    const uint64_t stores = power.disks[0]->operations;
    for (int i = 0; i < 50; i++) CHECK(one() == 1);
    const uint64_t log = power.disks[1]->operations;
    must(s->turn(1));                               // it had nothing to do
    CHECK(power.disks[1]->operations == log);
    refuses = true;
    CHECK(one() == 2);                              // and its outcome
    CHECK(power.disks[0]->operations == stores);
    must(s->keep());
    CHECK(power.disks[0]->barriers > 0);
    CHECK(power.disks[0]->operations > stores);
}

TEST_CASE("a store makes a point after some time, and two shards not at once", "[shard][log]")
{
    std::vector<uint64_t> all{OUTSIDE};
    const Teller::Machine machine{[](uint64_t, const Entry&) -> Expected<void> { return {}; }, {}};
    const Maker maker = [&](std::string_view type, uint64_t actor) { return Expected<std::unique_ptr<Body>>(std::make_unique<Teller>(all, actor, type, &machine)); };
    Shard::Settings settings;
    settings.cache_mb = 8;
    settings.shards = 2;
    settings.point_time = std::chrono::seconds(2);
    Power power[2];
    std::unique_ptr<Shard> s[2];
    const auto began = std::chrono::steady_clock::now();
    for (int i = 0; i < 2; i++) {
        settings.index = uint64_t(i);
        s[i] = must(open(power[i], true, settings, maker));
    }
    std::chrono::steady_clock::duration at[2]{};
    while (at[0].count() == 0) {
        for (int i: {0, 1}) {                       // the first would be the first
            must(s[i]->make("t@1"));                // a turn with something to do
            must(s[i]->turn(1));
            if (at[i].count() == 0 && s[i]->stats().points) at[i] = std::chrono::steady_clock::now() - began;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(at[0] >= settings.point_time);
    CHECK(at[1].count() > 0);
    CHECK(at[1] >= settings.point_time / 2);
    CHECK(at[1] < at[0]);
    CHECK(int64_t(s[1]->stats().points) <= 2 + (at[0] - at[1]) / settings.point_time);
}

TEST_CASE("the outcome of a turn", "[shard][log]")
{
    std::vector<uint64_t> all{OUTSIDE};
    int64_t takes = 0;
    bool refuses = false;
    const Teller::Machine machine{[&](uint64_t, const Entry&) -> Expected<void> {
        std::this_thread::sleep_for(std::chrono::milliseconds(takes));
        return refuses ? make_error(ErrorCode::REFUSED, "it takes too long") : Expected<void>{};
    }, {}};
    const Maker maker = [&](std::string_view type, uint64_t actor) { return Expected<std::unique_ptr<Body>>(std::make_unique<Teller>(all, actor, type, &machine)); };
    Shard::Settings settings;
    settings.cache_mb = 8;
    Power power;
    auto s = must(open(power, true, settings, maker));
    all[0] = must(s->make("t@1"));
    const auto one = [&](Shard& shard) {
        must(shard.send(all[0], note(0, 5)));
        must(shard.turn(1));
    };
    const auto crashed = [&](Power& p) {
        p.back([] { return false; });
        return open(p, false, settings, maker);
    };

    one(*s);
    CHECK(s->stats().outcomes == 0);
    SECTION("a long turn says that it refused nothing, and is not done otherwise again") {
        takes = 110;
        CHECK(s->last() == s->tried());
        one(*s);
        CHECK(s->stats().outcomes == 1);
        CHECK(s->last() == s->tried() + 1);         // the outcome
        const Seen was = seen(*s, 0, 0);
        takes = 0;
        refuses = true;
        Power other(power);
        CHECK_THAT(message_of(crashed(other)), ContainsSubstring("in the first run of a turn, and does not in another one"));
        refuses = false;
        const auto c = must(crashed(other));
        CHECK(seen(*c, 0, 0) == was);
        CHECK(c->stats().outcomes == 0);
        CHECK(c->last() == s->last());
        CHECK(c->has(s->last()));
        CHECK(c->has(s->tried()));
        CHECK_FALSE(c->has(s->last() + 1));
    }
    SECTION("the last turn may refuse something that it did not, and then it always does") {
        refuses = true;
        Power other(power);
        auto c = must(crashed(other));
        CHECK(seen(*c, 0, 0).bad.size() == 1);
        refuses = false;
        c.reset();
        c = must(crashed(other));
        CHECK(seen(*c, 0, 0).bad.size() == 1);
        CHECK(seen(*c, 0, 0).out.empty());
    }
}

TEST_CASE("a turn whose other run is another one is an error", "[shard][log]")
{
    std::vector<uint64_t> all{OUTSIDE};
    uint64_t bad = 0;
    const Teller::Machine machine{[&](uint64_t actor, const Entry&) { return actor == bad ? make_error(ErrorCode::REFUSED, "it takes too long") : Expected<void>{}; }, {}};
    const Maker maker = [&](std::string_view type, uint64_t actor) { return Expected<std::unique_ptr<Body>>(std::make_unique<Teller>(all, actor, type, &machine)); };
    Shard::Settings settings;
    settings.cache_mb = 8;
    Power power;
    auto s = must(open(power, true, settings, maker));
    const uint64_t one = must(s->make("t@1")), two = must(s->make("t@1"));
    must(s->turn(1));
    all[0] = bad = two;                         // whoever it writes to
    PackWriter w;
    w.number(5);
    w.number(5);
    must(s->send(one, w.out));
    must(s->turn(1));
    REQUIRE(s->stats().outcomes == 1);
    Power other(power);
    other.back([] { return true; });
    all[0] = one;                               // now to itself
    CHECK_THAT(message_of(open(other, false, settings, maker)), ContainsSubstring("the first run of the turn refused"));
}

TEST_CASE("an actor that stopped is still to take a type", "[shard][log]")
{
    std::vector<uint64_t> all{OUTSIDE};
    bool ill = false;
    const Teller::Machine machine{{}, [&](uint64_t) { return ill ? make_error(ErrorCode::IO, "it is not read") : Expected<void>{}; }};
    const Maker maker = [&](std::string_view type, uint64_t actor) { return Expected<std::unique_ptr<Body>>(std::make_unique<Teller>(all, actor, type, &machine)); };
    Shard::Settings settings;
    settings.cache_mb = 8;
    settings.loaded = 0;
    Power power;
    auto s = must(open(power, true, settings, maker));
    all[0] = must(s->make("t@1"));
    must(s->turn(1));
    ill = true;
    must(s->send(all[0], note(0, 5)));
    must(s->turn(2));
    REQUIRE(s->stuck().size() == 1);
    s->follow("t@2");
    must(s->turn(3));
    CHECK_FALSE(s->busy());
    CHECK_FALSE(s->following());                // it waits for nobody who does not move
    ill = false;
    s.reset();
    settings.turn = 1;
    s = must(open(power, false, settings, maker));
    CHECK(s->stuck().empty());
    CHECK(s->following());
    must(s->turn(4));                           // the message, and the type still waits
    CHECK(s->following());
    must(s->turn(4));
    CHECK_FALSE(s->following());
}

namespace {

// One shard on two disks, whose bodies do what the test says, and a second one that is opened from what a cut leaves.
struct One {
    std::vector<uint64_t> all{OUTSIDE};
    std::set<uint64_t> ill;                     // actors whose state is not read
    std::function<Expected<void>(uint64_t, const Entry&)> step;
    Teller::Machine machine{[this](uint64_t n, const Entry& e) { return step ? step(n, e) : Expected<void>{}; },
                            [this](uint64_t n) { return ill.contains(n) ? make_error(ErrorCode::IO, "it is not read") : Expected<void>{}; }};
    Maker maker = [this](std::string_view type, uint64_t actor) { return Expected<std::unique_ptr<Body>>(std::make_unique<Teller>(all, actor, type, &machine)); };
    Shard::Settings settings;
    Power power;
    std::unique_ptr<Shard> s;

    One() { settings.cache_mb = 8; settings.loaded = 0; }
    One(const One&) = delete;

    void open() { s.reset(); s = must(::open(power, false, settings, maker)); }
    void make() { s = must(::open(power, true, settings, maker)); }
    // As after a cut that leaves nothing that was not flushed.
    void crash()
    {
        Power left(power);
        s.reset();
        for (int i = 0; i < 2; i++) power.disks[i] = std::move(left.disks[i]);
        power.back([] { return false; });
        open();
    }
    std::vector<uint64_t> senders(uint64_t after = 0)
    {
        std::vector<uint64_t> l;
        must(s->outgoing(after, [&](const Shard::Out& o) { l.push_back(o.from); return true; }));
        return l;
    }
};

}

TEST_CASE("an actor that stopped goes on at its place", "[shard][log]")
{
    One o;
    o.settings.turn = 1;
    o.make();
    const uint64_t a = must(o.s->make("t@1")), b = must(o.s->make("t@1")), c = must(o.s->make("t@1"));
    must(o.s->turn(1));
    must(o.s->send(a, note(0, 5)));
    for (int i = 0; i < 3; i++) {
        for (const uint64_t n: {b, c}) must(o.s->send(n, note(0, 5)));
    }
    o.ill = {a};
    must(o.s->turn(1));
    REQUIRE(o.s->stuck().size() == 1);
    must(o.s->send(a, note(0, 5)));             // which does not send it to the end
    must(o.s->turn(1));
    CHECK(o.senders() == std::vector{b, c});
    o.ill.clear();
    o.open();
    must(o.s->turn(1));
    CHECK(o.senders() == std::vector{b, c, a});
}

TEST_CASE("an actor that goes on does so in each run, also when its turn comes late", "[shard][log]")
{
    One o;
    o.settings.turn = 1;
    o.settings.point_bytes = 1000;
    o.make();
    const uint64_t a = must(o.s->make("t@1")), b = must(o.s->make("t@1"));
    must(o.s->turn(1));
    for (const uint64_t n: {a, b}) must(o.s->send(n, note(0, 5)));
    o.ill = {a, b};
    must(o.s->turn(1));
    REQUIRE(o.s->stuck().size() == 2);
    o.ill.clear();
    o.open();
    const uint64_t points = o.s->stats().points;
    o.s->lose(0, 1, "", actors::Bytes(2000));   // so that this turn makes a point
    must(o.s->turn(1));
    REQUIRE(o.s->stats().points == points + 1);
    CHECK(o.senders() == std::vector{a});
    must(o.s->turn(1));
    REQUIRE(o.s->stats().points == points + 1);
    CHECK(o.senders() == std::vector{a, b});
    o.crash();
    CHECK(o.s->stats().run_again == 1);
    CHECK(o.senders() == std::vector{a, b});
}

TEST_CASE("an actor that stops keeps the type that it took", "[shard][log]")
{
    size_t seen_it = 0;
    for (int before = 1; before < 6; before++) {
        One o;
        o.make();
        const uint64_t a = must(o.s->make("t@1"));
        must(o.s->turn(1));
        for (int i = 0; i < before; i++) must(o.s->send(a, note(0, 5)));
        must(o.s->turn(1));
        o.step = [&](uint64_t, const Entry&) -> Expected<void> {
            o.ill = {a};
            return make_error(ErrorCode::REFUSED, "no");
        };
        o.s->follow("t@2");
        must(o.s->send(a, note(0, 5)));
        must(o.s->turn(2));
        REQUIRE(o.s->stuck().size() == 1);
        if (!o.s->stats().followed) continue;       // it stayed what it was
        seen_it++;
        CHECK(o.s->types() == std::map<std::string, uint64_t, std::less<>>{{"t@2", 1}});
    }
    CHECK(seen_it > 0);
}

TEST_CASE("a turn that only hears what was taken", "[shard][log]")
{
    One o;
    o.make();
    const uint64_t a = must(o.s->make("t@1"));
    must(o.s->send(a, note(0, 5)));
    must(o.s->turn(1));
    CHECK(o.senders().size() == 1);
    o.s->taken(100);                                // no more than there are
    o.s->forget_refused(100);
    must(o.s->turn(1));
    CHECK(o.senders().empty());
    o.crash();
    CHECK(o.senders().empty());
    must(o.s->send(a, note(0, 5)));
    o.s->lose(a, 1, "lost", {});
    must(o.s->turn(1));
    CHECK(o.senders().size() == 1);
    CHECK(seen(*o.s, 0, 0).bad.size() == 1);
}

TEST_CASE("a shard's log has what comes after its last points", "[shard][log]")
{
    One o;
    o.settings.point_bytes = 1;
    o.make();
    const uint64_t a = must(o.s->make("t@1"));
    for (int i = 0; i < 100; i++) {
        must(o.s->send(a, note(0, 5)));
        must(o.s->turn(i));
        CHECK(o.s->stats().logged < 8);
    }
    o.crash();
    CHECK(o.senders().size() == 100);
    CHECK(o.s->stats().run_again < 4);
}

TEST_CASE("what a shard writes into its log", "[shard][log]")
{
    using namespace turn_log;
    Calls calls;
    const actors::Bytes bytes{1, 2, 3};
    calls.add({Is::OPENED});
    calls.add({.is = Is::LOSE, .actor = 7, .number = uint64_t(-5), .text = "why", .bytes = bytes});
    const auto e = calls.with({-3, 1, 2, 3, 4});
    const actors::Bytes entry(e.begin(), e.end());
    auto t = must(Turn::of(entry));
    CHECK(t.head.now == -3);
    CHECK(std::tuple(t.head.turn, t.head.follow, t.head.refused_kept, t.head.shards) == std::tuple(1, 2, 3, 4));
    Call c{};
    REQUIRE(t.next(c));
    CHECK(c.is == Is::OPENED);
    REQUIRE(t.next(c));
    CHECK(std::tuple(c.is, c.actor, int64_t(c.number), c.text) == std::tuple(Is::LOSE, 7u, -5, "why"));
    CHECK(std::ranges::equal(c.bytes, bytes));
    CHECK_FALSE(t.next(c));
    CHECK(t.ok());

    // Of another version, or cut, or with something that is no call.
    auto other = entry;
    other[0]++;
    CHECK(has_error_code(Turn::of(other).error(), ErrorCode::UNSUPPORTED));
    for (size_t n = 0; n < entry.size(); n++) {
        auto cut = Turn::of(std::span(entry).first(n));
        size_t calls_there = 0;
        while (cut && cut->next(c)) calls_there++;
        CHECK((!cut || !cut->ok() || calls_there < 2));
    }
    other = entry;
    other.push_back(99);
    auto junk = must(Turn::of(other));
    while (junk.next(c)) {}
    CHECK_FALSE(junk.ok());

    const Outcome o{{{1, 2, "a"}, {3, 4, ""}}, {{5, 6, "b"}}};
    const auto out = o.bytes();
    const auto same = must(Outcome::of(out));
    CHECK(same.refused == o.refused);
    CHECK(same.stopped == o.stopped);
    for (size_t n = 0; n < out.size(); n++) CHECK_FALSE(Outcome::of(std::span(out).first(n)));
}

TEST_CASE("the states of actors are kept after a turn, not before", "[shard][log]")
{
    std::vector<uint64_t> all{OUTSIDE};
    const Maker maker = [&](std::string_view type, uint64_t actor) { return Expected<std::unique_ptr<Body>>(std::make_unique<Teller>(all, actor, type)); };
    Shard::Settings settings;
    settings.cache_mb = 8;
    Power power;
    auto s = must(open(power, true, settings, maker));
    all[0] = must(s->make("t@1"));
    CHECK_THAT(message_of(s->keep()), ContainsSubstring("has to have one before"));
    must(s->turn(1));
    must(s->keep());
    CHECK(s->stats().points > 0);
}
