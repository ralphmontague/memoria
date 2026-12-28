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

// Shards in a directory, with their threads (docs/actors-shard-design.md, 8).

#include <memoria/actors/shards.hpp>
#include <memoria/circuit/packed.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <atomic>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <thread>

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
    explicit Dir(std::string_view name): path(fs::temp_directory_path() / std::format("memoria-shards-{}-{}", name, ::getpid())) { fs::remove_all(path); }
    ~Dir() { std::error_code ec; fs::remove_all(path, ec); }
};

template <typename T>
T must(Expected<T> v)
{
    if (!v) throw std::runtime_error(std::string(v.error().message()));     // in any thread
    if constexpr (!std::is_void_v<T>) return std::move(*v);
}
template <typename T>
std::string message_of(const Expected<T>& v) { return v ? std::string("no error") : std::string(v.error().message()); }

std::atomic<uint64_t> broken{};

// It counts what it gets by sender, looks whether that is the next, and sends as many on as it is told, to the actors that it was told of.
struct Post final: Body {
    uint64_t self;
    std::vector<uint64_t> others;
    std::map<uint64_t, uint64_t> got, sent;
    uint64_t hash{};
    std::optional<int64_t> alarm;

    explicit Post(uint64_t n): self(n) {}

    static Bytes note(uint64_t from, uint64_t number, uint64_t hops)
    {
        PackWriter w;
        w.byte(0);
        w.number(from);
        w.number(number);
        w.number(hops);
        return std::move(w.out);
    }
    static Bytes book(const std::vector<uint64_t>& actors)
    {
        PackWriter w;
        w.byte(1);
        w.number(actors.size());
        for (const uint64_t a: actors) w.number(a);
        return std::move(w.out);
    }
    Expected<bool> open(circuit::Shelf& shelf) override
    {
        bool there = false;
        LOGOS_TRY_VOID(shelf.each(0, 1, [&](int64_t, std::span<const uint8_t> v) -> Expected<bool> {
            there = true;
            PackReader r(v);
            hash = r.fixed();
            for (size_t n = r.number(); n > 0; n--) others.push_back(r.number());
            for (auto* const m: {&got, &sent}) {
                for (size_t n = r.number(); n > 0; n--) {
                    const uint64_t a = r.number();
                    m->emplace(a, r.number());
                }
            }
            return true;
        }));
        return there;
    }
    Expected<void> take(const Entry& e, std::vector<Message>& out) override
    {
        if (e.tick) {
            alarm.reset();
            return {};
        }
        PackReader r(e.bytes);
        if (r.byte()) {
            others.clear();
            for (size_t n = r.number(); n > 0; n--) others.push_back(r.number());
            return {};
        }
        const uint64_t from = r.number(), number = r.number(), hops = r.number();
        if (number != ++got[from]) broken++;
        for (uint64_t i = 0; i < std::min<uint64_t>(hops, 2); i++) {
            hash = (hash + from + number + i) * 0x9e3779b97f4a7c15ull + self;
            const uint64_t to = hash >> 20 & 7 ? others[(hash >> 30) % others.size()] : OUTSIDE;
            out.push_back({to, note(self, ++sent[to], hops / 2)});
        }
        return {};
    }
    std::optional<int64_t> wake() const override { return alarm; }
    Expected<void> write(circuit::Shelf& shelf) override
    {
        PackWriter w;
        w.fixed(hash);
        w.number(others.size());
        for (const uint64_t a: others) w.number(a);
        for (const auto* const m: {&got, &sent}) {
            w.number(m->size());
            for (const auto& [a, n]: *m) {
                w.number(a);
                w.number(n);
            }
        }
        return shelf.put(0, w.out);
    }
    void done(bool) noexcept override {}
};

const Maker posts = [](std::string_view, uint64_t actor) -> Expected<std::unique_ptr<Body>> { return std::make_unique<Post>(actor); };

}

TEST_CASE("many threads, many shards: each message once and in order", "[shards]")
{
    const Dir dir("many");
    Shards::Settings settings;
    settings.shards = 5;
    settings.threads = 3;
    settings.pin = false;
    settings.shard.keep_entries = 20;
    settings.shard.turn = 50;
    settings.shard.cache_mb = 8;
    std::mutex lock;
    std::set<std::pair<uint64_t, uint64_t>> out;            // (shard, number): what comes again is the same
    std::map<uint64_t, uint64_t> out_of;
    const auto take_out = [&](uint64_t shard, const Shard::Out& o) {
        const std::lock_guard guard(lock);
        if (out.emplace(shard, o.number).second) {
            PackReader r(o.bytes);
            r.byte();
            if (r.number() != o.from || r.number() != ++out_of[o.from]) broken++;
        }
        return true;
    };
    auto shards = must(Shards::open(dir.path, settings, posts, take_out));
    CHECK(shards->size() == 5);
    CHECK(shards->threads() == 3);
    std::vector<uint64_t> actors;
    for (int i = 0; i < 23; i++) actors.push_back(must(shards->make("post")));
    for (const uint64_t a: actors) must(shards->send(a, Post::book(actors)));
    std::set<uint64_t> where;
    for (const uint64_t a: actors) where.insert(shard_of(a));
    CHECK(where.size() == 5);

    constexpr uint64_t CLIENTS = 4;
    std::map<std::pair<uint64_t, uint64_t>, uint64_t> sent, got;
    std::vector<std::map<uint64_t, uint64_t>> numbers(CLIENTS);
    for (int round = 0; round < 6; round++) {
        std::vector<std::thread> clients;
        for (uint64_t c = 0; c < CLIENTS; c++) {
            clients.emplace_back([&, c] {
                std::mt19937_64 dice(c * 100 + uint64_t(round));
                std::atomic<int> left{0};
                for (int i = 0; i < 120; i++) {
                    const uint64_t a = actors[dice() % actors.size()];
                    Bytes m = Post::note(c + 1, ++numbers[c][a], dice() % 16);
                    if (dice() % 10 == 0) must(shards->send(a, std::move(m)));
                    else {
                        left++;
                        shards->send(a, std::move(m), [&](Expected<void> st) {
                            if (!st) broken++;
                            left--;
                        });
                    }
                }
                while (left.load() > 0) std::this_thread::yield();
            });
        }
        for (auto& t: clients) t.join();
        // A client's message was durable when it was answered; what came of it may be anywhere when the shards go.
        if (round % 2) shards->rest();
        if (round % 3 == 2) must(shards->stop());
        shards.reset();
        settings.threads = 1 + size_t(round) % 5;
        shards = must(Shards::open(dir.path, settings, posts, take_out));
        CHECK(shards->size() == 5);
    }
    shards->rest();
    for (uint64_t c = 0; c < CLIENTS; c++) {
        for (const auto& [a, n]: numbers[c]) sent[{c + 1, a}] = n;
    }
    uint64_t went = 0;
    for (const uint64_t a: actors) {
        must(shards->look(a, [&](Body& b) {
            const auto& p = static_cast<const Post&>(b);
            for (const auto& [to, n]: p.sent) {
                if (to == OUTSIDE) went += n;
                else sent[{a, to}] = n;
            }
            for (const auto& [from, n]: p.got) got[{from, a}] = n;
        }));
    }
    CHECK(sent == got);
    CHECK(went == out.size());
    CHECK(went > 100);
    CHECK(broken == 0);
    for (const auto& s: shards->stats()) CHECK(s.why == "");
    must(shards->stop());
    CHECK_THAT(message_of(shards->send(actors[0], {})), ContainsSubstring("the shards are closed"));
    CHECK_THAT(message_of(shards->make("post")), ContainsSubstring("the shards are closed"));
}

TEST_CASE("what was under way between shards at a stop comes after the next open, by itself", "[shards]")
{
    const Dir dir("under-way");
    Shards::Settings settings;
    settings.shards = 4;
    settings.threads = 4;
    settings.pin = false;
    settings.shard.cache_mb = 4;
    const auto none = [](uint64_t, const Shard::Out&) { return true; };
    for (int round = 0; round < 20; round++) {
        const std::string path = dir.path / std::to_string(round);
        std::vector<uint64_t> actors;
        std::map<std::pair<uint64_t, uint64_t>, uint64_t> sent, got;
        {
            auto s = must(Shards::open(path, settings, posts, none));
            for (int i = 0; i < 8; i++) actors.push_back(must(s->make("post")));
            for (const uint64_t a: actors) must(s->send(a, Post::book(actors)));
            for (const uint64_t a: actors) {
                sent[{1, a}] = 1;
                must(s->send(a, Post::note(1, 1, 200)));
            }
            must(s->stop());                    // the states are written, and nobody has an entry to take again
        }
        auto s = must(Shards::open(path, settings, posts, none));
        s->rest();                              // nothing is sent that would wake a shard
        for (const uint64_t a: actors) {
            must(s->look(a, [&](Body& b) {
                const auto& p = static_cast<const Post&>(b);
                for (const auto& [to, n]: p.sent) {
                    if (to != OUTSIDE) sent[{a, to}] = n;
                }
                for (const auto& [from, n]: p.got) got[{from, a}] = n;
            }));
        }
        CHECK(sent == got);
        must(s->stop());
        s->rest();                              // of closed ones too
    }
    CHECK(broken == 0);
}

TEST_CASE("how many shards there are", "[shards]")
{
    const Dir dir("count");
    Shards::Settings settings;
    settings.pin = false;
    settings.shard.cache_mb = 4;
    const auto none = [](uint64_t, const Shard::Out&) { return true; };
    {
        auto s = must(Shards::open(dir.path / "auto", settings, posts, none));
        CHECK(s->size() == usable_cpus().size());
        CHECK(s->threads() == usable_cpus().size());
        CHECK_THAT(message_of(s->send(actor_of(60'000, 1 << 20), {})), ContainsSubstring("there is no actor"));
        CHECK_THAT(message_of(s->send(1 << 20, {})), ContainsSubstring("there is no actor"));
    }
    settings.heaps = 1 << 20;
    CHECK_THAT(message_of(Shards::open(dir.path / "heaps", settings, posts, none)), ContainsSubstring("threads want a heap each from 1048576 on, and the process has"));
    settings.heaps = -1;
    settings.shards = 3;
    const uint64_t a = must(must(Shards::open(dir.path / "three", settings, posts, none))->make("post"));
    settings.shards = 7;                // the directory keeps what it has
    settings.threads = 2;
    {
        auto s = must(Shards::open(dir.path / "three", settings, posts, none));
        CHECK(s->size() == 3);
        CHECK(s->threads() == 2);
        must(s->look(a, [&](Body& b) { CHECK(static_cast<Post&>(b).self == a); }));
    }
    {
        auto s = must(Shards::open(dir.path / "three", settings, posts, none));
        CHECK_THAT(message_of(Shards::open(dir.path / "three", settings, posts, none)), ContainsSubstring("shards.data is open already"));
    }
    const auto first_bytes = [&](std::string_view bytes) {
        std::fstream f(dir.path / "three" / "shards.data", std::ios::in | std::ios::out | std::ios::binary);
        f.write(bytes.data(), std::streamsize(bytes.size()));
    };
    first_bytes("somebody's");
    CHECK_THAT(message_of(Shards::open(dir.path / "three", settings, posts, none)), ContainsSubstring("is no device of many stores"));
    // Its making was cut before the header: nobody had an actor there yet, and it is made anew.
    first_bytes(std::string(4096, '\0'));
    {
        auto s = must(Shards::open(dir.path / "three", settings, posts, none));
        CHECK(s->size() == 7);
        CHECK_THAT(message_of(s->send(a, {})), ContainsSubstring("there is no actor"));
    }
}

TEST_CASE("shards that commit together share flushes", "[shards]")
{
    const Dir dir("flushes");
    Shards::Settings settings;
    settings.shards = 6;
    settings.pin = false;
    settings.shard.cache_mb = 4;
    auto s = must(Shards::open(dir.path, settings, posts, [](uint64_t, const Shard::Out&) { return true; }));
    std::vector<uint64_t> actors;
    for (int i = 0; i < 6; i++) actors.push_back(must(s->make("post")));
    std::vector<std::thread> clients;
    for (uint64_t c = 0; c < 6; c++) {
        clients.emplace_back([&, c] {
            for (uint64_t i = 1; i <= 100; i++) must(s->send(actors[c], Post::note(c + 1, i, 0)));
        });
    }
    for (auto& t: clients) t.join();
    const auto f = s->flushes();
    CHECK(f.asked >= 1200);                     // two for each message that somebody waited for
    CHECK(f.made <= f.asked);
    CHECK(f.made > 0);
    CHECK(broken == 0);
}

TEST_CASE("an actor under a number that was given before", "[shards]")
{
    const Dir dir("reserved");
    Shards::Settings settings;
    settings.shards = 3;
    const Maker maker = [](std::string_view type, uint64_t n) -> Expected<std::unique_ptr<Body>> {
        if (type != "post") return make_error(ErrorCode::NOT_FOUND, "no type {}", type);
        return std::make_unique<Post>(n);
    };
    const auto open = [&] { return must(Shards::open(dir.path.string(), settings, maker, [](uint64_t, const Shard::Out&) { return true; })); };
    const auto wait = [](auto call) {
        const auto p = std::make_shared<std::promise<Expected<void>>>();
        auto f = p->get_future();
        call([p](Expected<void> r) { p->set_value(std::move(r)); });
        return f.get();
    };
    const auto reserve = [](Shards& s, uint64_t n) {
        const auto p = std::make_shared<std::promise<Expected<uint64_t>>>();
        auto f = p->get_future();
        s.reserve(n, [p](Expected<uint64_t> r) { p->set_value(std::move(r)); });
        return must(f.get());
    };
    uint64_t first{}, never{};
    {
        auto shards = open();
        first = reserve(*shards, 10);
        never = reserve(*shards, 10);
        // It has its first message at once, and a look that was asked for after it sees that.
        std::atomic<bool> made{};
        shards->make("post", first + 3, Post::note(7, 1, 0), [&](Expected<void> r) { made = bool(r); });
        uint64_t got = 0;
        must(shards->look(first + 3, [&](Body& b) { got = static_cast<Post&>(b).got[7]; }));
        CHECK(got == 1);
        CHECK(made);
        CHECK_THAT(message_of(wait([&](auto then) { shards->make("post", first + 3, {}, then); })), ContainsSubstring("already"));
        CHECK_THAT(message_of(wait([&](auto then) { shards->make("post", never + 10, {}, then); })), ContainsSubstring("not reserved"));
        CHECK_THAT(message_of(wait([&](auto then) { shards->make("other", first + 4, {}, then); })), ContainsSubstring("no type"));
        CHECK_THAT(message_of(shards->look(first + 4, [](Body&) {})), ContainsSubstring("no actor"));
        // An ordinary one gets a number after all of them.
        for (int i = 0; i < 3; i++) {
            const uint64_t a = must(shards->make("post"));
            for (const uint64_t from: {first, never}) {
                if (shard_of(a) == shard_of(from)) CHECK(number_of(a) >= number_of(from) + 10);
            }
        }
        must(shards->stop());
    }
    auto shards = open();
    uint64_t got = 0;
    must(shards->look(first + 3, [&](Body& b) { got = static_cast<Post&>(b).got[7]; }));
    CHECK(got == 1);
    // Numbers that were given and not used are not given again.
    for (int i = 0; i < 6; i++) {
        const uint64_t again = reserve(*shards, 1);
        for (const uint64_t from: {first, never}) {
            if (shard_of(again) == shard_of(from)) CHECK(number_of(again) >= number_of(from) + 10);
        }
    }
    std::map<uint64_t, std::string> all;
    for (uint64_t i = 0; i < shards->size(); i++) {
        must(wait([&](auto then) { shards->inside(i, [&](Shard& s) { must(s.actors([&](uint64_t a, std::string_view type) { all.emplace(a, type); return true; })); }, then); }));
    }
    CHECK(all.size() == 4);
    CHECK(all[first + 3] == "post");
    must(shards->stop());
    CHECK_THAT(message_of(shards->look(first + 3, [](Body&) {})), ContainsSubstring("closed"));
}

// ---- What a host of a database needs (docs/reeve-actors-design.md, 8)

namespace {

// It keeps the texts that it gets. "ask" makes it want to hear of an open, "out" and "lost" are sent there, "stop" fails.
struct Log final: Body {
    std::vector<std::string> had;
    bool wants{};

    Expected<bool> open(circuit::Shelf& shelf) override
    {
        bool there = false;
        LOGOS_TRY_VOID(shelf.each(0, 1, [&](int64_t, std::span<const uint8_t> v) -> Expected<bool> {
            there = true;
            PackReader r(v);
            wants = r.byte();
            for (size_t n = r.number(); n > 0; n--) had.emplace_back(r.text());
            return true;
        }));
        return there;
    }
    Expected<void> take(const Entry& e, std::vector<Message>& out) override
    {
        std::string text(e.bytes.begin(), e.bytes.end());
        if (e.opened) text = "opened";
        if (text == "ask") wants = true;
        if (text == "stop") return make_error(ErrorCode::INVALID_ARGUMENT, "it stops");
        if (text.starts_with("out")) out.push_back({OUTSIDE, Bytes(text.begin(), text.end())});
        if (text.starts_with("lost")) out.push_back({LOST, Bytes(text.begin(), text.end())});
        had.push_back(std::move(text));
        return {};
    }
    std::optional<int64_t> wake() const override { return {}; }
    bool asks() const override { return wants; }
    Expected<void> write(circuit::Shelf& shelf) override
    {
        PackWriter w;
        w.byte(wants);
        w.number(had.size());
        for (const auto& t: had) w.text(t);
        return shelf.put(0, w.out);
    }
    void done(bool) noexcept override {}
};

struct Logs {
    Dir dir;
    Shards::Settings settings;
    std::mutex lock;
    std::vector<std::string> out;
    std::vector<std::pair<uint64_t, uint64_t>> numbers;
    bool takes{true};
    std::unique_ptr<Shards> s;

    explicit Logs(std::string_view name): dir(name)
    {
        settings.shards = 3;
        settings.pin = false;
        settings.shard.cache_mb = 8;
    }
    void open()
    {
        s = must(Shards::open(dir.path, settings, [](std::string_view type, uint64_t) -> Expected<std::unique_ptr<Body>> {
            if (type != "log") return make_error(ErrorCode::INVALID_ARGUMENT, "no type `{}`", type);
            return std::make_unique<Log>();
        }, [this](uint64_t shard, const Shard::Out& o) {
            const std::lock_guard guard(lock);
            out.emplace_back(o.bytes.begin(), o.bytes.end());
            numbers.emplace_back(shard, o.number);
            return takes;
        }));
    }
    static Bytes bytes(std::string_view t) { return {t.begin(), t.end()}; }
    std::vector<uint64_t> names(size_t shards)          // one in each
    {
        std::map<uint64_t, uint64_t> by;
        while (by.size() < shards) {
            std::promise<Expected<uint64_t>> p;
            s->reserve(1, [&](Expected<uint64_t> n) { p.set_value(std::move(n)); });
            const uint64_t n = must(p.get_future().get());
            by.emplace(shard_of(n), n);
        }
        std::vector<uint64_t> r;
        for (const auto& [shard, n]: by) r.push_back(n);
        return r;
    }
    std::string give(std::vector<Shards::Given> all)
    {
        std::promise<Expected<void>> p;
        s->give(std::move(all), [&](Expected<void> r) { p.set_value(std::move(r)); });
        return message_of(p.get_future().get());
    }
    std::string had(uint64_t actor)
    {
        std::string r;
        const auto st = s->look(actor, [&](Body& b) { for (const auto& t: static_cast<Log&>(b).had) r += (r.empty() ? "" : " ") + t; });
        return st ? r : "error: " + std::string(st.error().message());
    }
    std::vector<std::string> refused(uint64_t shard)
    {
        std::vector<std::string> r;
        std::promise<void> p;
        s->inside(shard, [&](Shard& x) {
            must(x.refused([&](const Shard::Refused& f) { r.push_back(std::format("{}|{}", f.why, std::string(f.bytes.begin(), f.bytes.end()))); return true; }));
        }, [&](Expected<void>) { p.set_value(); });
        p.get_future().get();
        return r;
    }
};

}

TEST_CASE("many messages at once are all there or none", "[shards]")
{
    Logs l("give");
    l.open();
    const auto a = l.names(3);
    using G = Shards::Given;
    const auto b = Logs::bytes;
    CHECK(l.give({}) == "no error");
    CHECK(l.give({G{a[0], b("1"), "log"}, G{a[1], b("2"), "log"}, G{a[0], b("3")}, G{a[2], b("4"), "log"}, G{a[1], b("5")}}) == "no error");
    CHECK(l.had(a[0]) == "1 3");
    CHECK(l.had(a[1]) == "2 5");            // give() waited for the other shards
    CHECK(l.had(a[2]) == "4");
    for (int i = 0; i < 100; i++) {         // one way and the other in turn, and nothing overtakes
        REQUIRE(l.give({G{a[0], b("x")}, G{a[1], b(std::format("{}", 2 * i))}}) == "no error");
        REQUIRE(l.give({G{a[1], b(std::format("{}", 2 * i + 1))}}) == "no error");
    }
    std::string all = "2 5";
    for (int i = 0; i < 200; i++) all += std::format(" {}", i);
    CHECK(l.had(a[1]) == all);
    const auto more = l.names(3);
    CHECK_THAT(l.give({G{more[0], b("1"), "log"}, G{more[0] + 1000, b("2")}}), ContainsSubstring("there is no actor"));
    CHECK_THAT(l.had(more[0]), ContainsSubstring("there is no actor"));
    CHECK_THAT(l.give({G{more[0], b("1"), "nothing"}}), ContainsSubstring("no type `nothing`"));
    CHECK(l.give({G{more[0], b("1"), "log"}}) == "no error");
    CHECK(l.had(more[0]) == "1");
    // One whose shard is not that of the first cannot be known: it is among the refused.
    CHECK(l.give({G{a[0], b("y")}, G{more[1], b("nobody")}}) == "no error");
    CHECK(l.refused(shard_of(more[1])) == std::vector<std::string>{"there is no such actor|nobody"});
    l.s.reset();
    l.open();
    CHECK(l.had(a[1]) == all);
}

TEST_CASE("what is carried from a store comes once", "[shards]")
{
    Logs l("carry");
    l.open();
    const auto a = l.names(2);
    std::atomic<int> told{};
    const auto carry = [&](uint64_t n, uint64_t to, std::string_view text, std::string type = {}) { l.s->carry(n, {to, Logs::bytes(text), std::move(type)}, [&] { told++; }); };
    CHECK(l.s->carried() == 0);
    carry(5, a[0], "one", "log");
    carry(6, a[1], "two", "log");
    carry(7, a[0], "three");
    l.s->rest();
    CHECK(told == 3);
    carry(5, a[0], "one", "log");
    carry(7, a[0], "three");
    l.s->rest();
    CHECK(told == 5);
    CHECK(l.had(a[0]) == "one three");
    l.s.reset();
    l.open();
    CHECK(l.s->carried() == 7);
    carry(6, a[1], "two", "log");
    carry(7, a[0], "three");
    carry(8, a[1], "four");
    l.s->rest();
    CHECK(told == 8);
    CHECK(l.had(a[0]) == "one three");
    CHECK(l.had(a[1]) == "two four");
}

TEST_CASE("what is carried is not overtaken", "[shards]")
{
    Logs l("order");
    l.settings.shards = 2;
    l.open();
    std::vector<uint64_t> actors;
    std::string all;
    for (int i = 0; i < 20; i++) {
        for (const uint64_t n: l.names(2)) actors.push_back(n);
    }
    uint64_t number = 0;
    std::atomic<int> bad{};
    const auto ok = [&](Expected<void> r) { bad += !r; };
    for (const uint64_t a: actors) {
        // The shard's thread is held, so that all of it is there at once.
        std::promise<void> go;
        const auto wait = go.get_future().share();
        l.s->inside(shard_of(a), [wait](Shard&) { wait.get(); }, [](Expected<void>) {});
        l.s->carry(++number, {a, Logs::bytes("0"), "log"}, [] {});
        l.s->give({{a, Logs::bytes("1")}}, ok);
        l.s->carry(++number, {a, Logs::bytes("2")}, [] {});
        l.s->send(a, Logs::bytes("3"), ok);
        l.s->room(a, [&](Expected<uint64_t> r) { bad += !r; });
        go.set_value();
    }
    for (const uint64_t a: actors) CHECK(l.had(a) == "0 1 2 3");
    CHECK(bad == 0);
}

TEST_CASE("what goes out and is not taken comes again", "[shards]")
{
    Logs l("untaken");
    l.takes = false;
    l.open();
    const uint64_t a = l.names(1)[0];
    REQUIRE(l.give({{a, Logs::bytes("out1"), "log"}, {a, Logs::bytes("out2")}, {a, Logs::bytes("out3")}}) == "no error");
    l.s->rest();
    CHECK(l.out == std::vector<std::string>{"out1", "out2", "out3"});
    // The second alone does not free the first: it is durable when both are.
    std::atomic<int> told{};
    l.s->taken(l.numbers[1].first, l.numbers[1].second, [&](Expected<void> r) { told += r ? 1 : 100; });
    l.s->rest();
    CHECK(told == 0);
    std::promise<void> both;
    l.s->taken(l.numbers[0].first, l.numbers[0].second, [&](Expected<void> r) { told += r ? 1 : 100; both.set_value(); });
    both.get_future().get();
    l.s->rest();
    CHECK(told == 2);
    l.s.reset();                    // as a crash
    l.out.clear();
    l.numbers.clear();
    l.open();
    l.s->rest();
    CHECK(l.out == std::vector<std::string>{"out3"});
    l.s->taken(l.numbers[0].first, l.numbers[0].second, {});
    l.s->rest();
    REQUIRE(l.s->stop());
    l.s.reset();
    l.out.clear();
    l.open();
    l.s->rest();
    CHECK(l.out.empty());
}

TEST_CASE("a body that asks hears of an open", "[shards]")
{
    Logs l("opened");
    const bool kept = GENERATE(false, true);
    l.settings.shard.keep_entries = GENERATE(1, 100);
    CAPTURE(kept, l.settings.shard.keep_entries);
    l.open();
    const auto a = l.names(2);
    REQUIRE(l.give({{a[0], Logs::bytes("ask"), "log"}, {a[1], Logs::bytes("not"), "log"}}) == "no error");
    const auto again = [&] {
        l.s->rest();
        if (kept) REQUIRE(l.s->stop());
        l.s.reset();
        l.open();
        l.s->rest();
    };
    again();
    CHECK(l.had(a[0]) == "ask opened");
    CHECK(l.had(a[1]) == "not");
    REQUIRE(l.s->send(a[0], Logs::bytes("more")));
    again();
    CHECK(l.had(a[0]) == "ask opened more opened");
    CHECK(l.had(a[1]) == "not");
}

TEST_CASE("a full actor, and what is refused", "[shards]")
{
    Logs l("full");
    l.settings.shard.longest = 2;
    l.settings.shard.refused_kept = 3;
    l.open();
    const uint64_t a = l.names(1)[0];
    REQUIRE(l.give({{a, Logs::bytes("0"), "log"}}) == "no error");
    const auto room = [&](uint64_t n) {
        std::promise<Expected<uint64_t>> p;
        l.s->room(n, [&](Expected<uint64_t> r) { p.set_value(std::move(r)); });
        const auto r = p.get_future().get();
        return r ? std::to_string(*r) : std::string(r.error().message());
    };
    CHECK(room(a) == "2");
    CHECK_THAT(room(a + 1), ContainsSubstring("there is no actor"));
    // In the shard's own thread nothing is taken in between.
    std::promise<std::string> p;
    l.s->inside(shard_of(a), [&](Shard& s) {
        must(s.send(a, Logs::bytes("1")));
        must(s.send(a, Logs::bytes("2")));
        std::string r = std::to_string(must(s.room(a))) + " " + message_of(s.send(a, Logs::bytes("3")));
        must(s.send(a, Logs::bytes("4"), true));
        p.set_value(r);
    }, [](Expected<void>) {});
    CHECK_THAT(p.get_future().get(), ContainsSubstring("0 2 messages wait for the actor"));
    l.s->rest();
    CHECK(l.had(a) == "0 1 2 4");
    REQUIRE(l.s->send(a, Logs::bytes("lost1")));
    REQUIRE(l.s->send(a, Logs::bytes("stop")));
    l.s->lose(a, "why", Logs::bytes("it"));
    l.s->rest();
    const uint64_t shard = shard_of(a);
    CHECK(l.refused(shard) == std::vector<std::string>{"|lost1", "it stops|stop", "why|it"});
    REQUIRE(l.s->send(a, Logs::bytes("lost2")));
    l.s->rest();
    CHECK(l.refused(shard) == std::vector<std::string>{"it stops|stop", "why|it", "|lost2"});
    l.s.reset();
    l.open();
    CHECK(l.refused(shard) == std::vector<std::string>{"it stops|stop", "why|it", "|lost2"});
}

TEST_CASE("all shards are told a type", "[shards][versions]")
{
    struct Named final: Body {
        std::string type, was;
        explicit Named(std::string_view t): type(t) {}
        Expected<bool> open(circuit::Shelf& shelf) override
        {
            bool there = false;
            LOGOS_TRY_VOID(shelf.each(0, 1, [&](int64_t, std::span<const uint8_t> v) -> Expected<bool> { was.assign(v.begin(), v.end()); return there = true; }));
            return there;
        }
        Expected<void> take(const Entry&, std::vector<Message>&) override { return {}; }
        Expected<bool> follow(Body& before, const Entry&, std::vector<Message>&) override
        {
            was = static_cast<Named&>(before).was + static_cast<Named&>(before).type + " ";
            return true;
        }
        std::optional<int64_t> wake() const override { return {}; }
        Expected<void> write(circuit::Shelf& shelf) override { return shelf.put(0, std::span(reinterpret_cast<const uint8_t*>(was.data()), was.size())); }
        void done(bool) noexcept override {}
    };
    const Dir dir("told");
    Shards::Settings settings;
    settings.shards = 4;
    settings.threads = 2;
    settings.pin = false;
    settings.shard.cache_mb = 8;
    std::unique_ptr<Shards> s;
    const auto open = [&] {
        s = must(Shards::open(dir.path, settings, [](std::string_view type, uint64_t) -> Expected<std::unique_ptr<Body>> { return std::make_unique<Named>(type); },
                              [](uint64_t, const Shard::Out&) { return true; }));
    };
    const auto follow = [&](std::string_view type) {
        std::promise<Expected<void>> p;
        s->follow(type, [&](Expected<void> r) { p.set_value(std::move(r)); });
        must(p.get_future().get());
    };
    const auto types = [&] {
        std::promise<Expected<Shards::Types>> p;
        s->types([&](Expected<Shards::Types> r) { p.set_value(std::move(r)); });
        const auto t = must(p.get_future().get());
        std::string r;
        for (const auto& [type, n]: t.actors) r += std::format("{} {}, ", type, n);
        for (const auto& [kind, type]: t.told) r += std::format("{}: {}, ", kind, type);
        return r;
    };
    open();
    std::vector<uint64_t> all;
    for (int i = 0; i < 1000; i++) {
        const std::string type = i % 10 ? "a@1" : "ab@1";
        std::promise<Expected<uint64_t>> p;
        s->make(type, [&](Expected<uint64_t> n) { p.set_value(std::move(n)); });
        all.push_back(must(p.get_future().get()));
    }
    CHECK(types() == "a@1 900, ab@1 100, ");
    follow("a@2");
    // Sent after it, or asked after it.
    must(s->look(all[1], [](Body& b) { CHECK(static_cast<Named&>(b).type == "a@2"); }));
    // Of all, when they have it.
    for (uint64_t shard = 0; shard < 4; shard++) {
        std::promise<void> p;
        s->inside(shard, [](Shard& x) { CHECK((x.types().contains("a@2") && !x.types().contains("a@1"))); }, [&](Expected<void> r) { must(std::move(r)); p.set_value(); }, true);
        p.get_future().get();
    }
    CHECK(types() == "a@2 900, ab@1 100, a: a@2, ");
    s->rest();
    follow("a@3");
    s.reset();                                  // in the midst of it, perhaps
    open();
    s->rest();
    CHECK(types() == "a@3 900, ab@1 100, a: a@3, ");
    must(s->look(all[1], [](Body& b) { CHECK(static_cast<Named&>(b).was == "a@1 a@2 "); }));
    must(s->look(all[0], [](Body& b) { CHECK(static_cast<Named&>(b).was.empty()); }));
}
