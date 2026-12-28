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
#include <catch2/matchers/catch_matchers_string.hpp>

#include <atomic>
#include <filesystem>
#include <format>
#include <fstream>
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
    const auto none = [](uint64_t, const Shard::Out&) {};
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
    const auto none = [](uint64_t, const Shard::Out&) {};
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
    auto s = must(Shards::open(dir.path, settings, posts, [](uint64_t, const Shard::Out&) {}));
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
