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

// A shard whose store left its last commit at the open says so, and with two flushes the damage is an error (docs/oltp-single-flush-design.md, 4).
// The same of a shard with a log loses nothing.

#include "last_point.hpp"

#include <memoria/actors/shards.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/store/device/shared_device.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstdlib>
#include <filesystem>
#include <format>
#include <string>
#include <vector>

#include <unistd.h>

using namespace memoria;
using memoria::tests::LastPoint;
using Catch::Matchers::ContainsSubstring;
using actors::Shard;
using actors::Shards;
namespace fs = std::filesystem;

namespace {

struct Dir {
    fs::path path;
    explicit Dir(std::string_view name): path(fs::temp_directory_path() / std::format("memoria-shard-damage-{}-{}", name, ::getpid())) { fs::remove_all(path); }
    ~Dir() { std::error_code ec; fs::remove_all(path, ec); }
};

template <typename T>
T must(Expected<T> v)
{
    if (!v) throw std::runtime_error(std::string(v.error().message()));
    if constexpr (!std::is_void_v<T>) return std::move(*v);
}

// It has the bytes that it was sent.
struct Kept final: actors::Body {
    std::string text;
    Expected<bool> open(circuit::Shelf& shelf) override
    {
        bool there = false;
        LOGOS_TRY_VOID(shelf.each(0, 1, [&](int64_t, std::span<const uint8_t> v) -> Expected<bool> {
            text.assign(v.begin(), v.end());
            there = true;
            return true;
        }));
        return there;
    }
    Expected<void> take(const actors::Entry& e, std::vector<actors::Message>&) override
    {
        if (!e.tick) text.append(e.bytes.begin(), e.bytes.end());
        return {};
    }
    std::optional<int64_t> wake() const override { return {}; }
    Expected<void> write(circuit::Shelf& shelf) override { return shelf.put(0, actors::Bytes(text.begin(), text.end())); }
    void done(bool) noexcept override {}
};

const actors::Maker MAKER = [](std::string_view, uint64_t) -> Expected<std::unique_ptr<actors::Body>> { return std::make_unique<Kept>(); };

// A directory of two shards, an actor in each, and what a power cut leaves of it after each was told that it has "abc".
struct Two {
    Dir dir{"at"}, left{"left"};
    Shards::Settings settings;
    uint64_t actors[2]{};

    explicit Two(bool log, bool two_flushes)
    {
        settings.shards = 2;
        settings.pin = false;
        settings.shard.cache_mb = 8;
        settings.shard.log = log;
        settings.shard.two_flushes = two_flushes;
        auto shards = open(dir);
        for (int i = 0; i < 2; i++) {
            const uint64_t a = must(shards->make("kept"));
            actors[actors::shard_of(a)] = a;
        }
        REQUIRE((actors[0] && actors[1]));
        for (const char c: {'a', 'b', 'c'}) for (const uint64_t a: actors) must(shards->send(a, {uint8_t(c)}));
        shards->rest();
        fs::copy(dir.path, left.path, fs::copy_options::recursive);
    }
    std::unique_ptr<Shards> open(const Dir& of) const { return must(Shards::open(of.path, settings, MAKER, [](uint64_t, const Shard::Out&) { return true; })); }
    LastPoint::Kind damage(uint64_t shard) const
    {
        auto device = must(store::SharedDevice::open(must(store::FileDevice::open(left.path / "shards.data", {}))))->part(shard);
        LastPoint point(*device);
        REQUIRE(point.size() > 1);
        point.damage_all();
        return point.kind;
    }
    std::string text(Shards& shards, uint64_t shard) const
    {
        std::string t;
        must(shards.look(actors[shard], [&](actors::Body& b) { t = static_cast<const Kept&>(b).text; }));
        return t;
    }
};

bool forced() { return std::getenv("MEMORIA_SWMR_SINGLE_FLUSH"); }

}

TEST_CASE("shard damage: a last commit of one flush is left, and that is said", "[shards]")
{
    if (forced()) SKIP("the environment says how many flushes there are");
    Two two(false, false);
    CHECK(two.damage(1) == LastPoint::Kind::UNFLUSHED);
    {
        auto s = two.open(two.left);
        CHECK(s->stats()[0].loss == "");
        CHECK_THAT(s->stats()[1].loss, ContainsSubstring("is not whole"));
        CHECK(two.text(*s, 0) == "abc");
        CHECK(two.text(*s, 1) == "ab");
        must(s->send(two.actors[1], {'d'}));
        must(s->stop());
    }
    auto s = two.open(two.left);
    CHECK(s->stats()[1].loss == "");
    CHECK(two.text(*s, 1) == "abd");
}

TEST_CASE("shard damage: a last commit of two flushes is an error", "[shards]")
{
    if (forced()) SKIP("the environment says how many flushes there are");
    Two two(false, true);
    CHECK(two.damage(1) == LastPoint::Kind::FLUSHED);
    two.settings.shard.two_flushes = false;         // how the commit was written decides
    CHECK_THROWS(two.open(two.left));
}

TEST_CASE("shard damage: a log has what the store lost", "[shards]")
{
    if (forced()) SKIP("the environment says how many flushes there are");
    Two two(true, false);
    CHECK(two.damage(1) == LastPoint::Kind::UNFLUSHED);
    auto s = two.open(two.left);
    CHECK(s->stats()[1].loss == "");
    CHECK(two.text(*s, 0) == "abc");
    CHECK(two.text(*s, 1) == "abc");
}

// The mark that a shard's log is made was in the commit that the store left.
TEST_CASE("shard damage: a log that has turns is not made anew", "[shards]")
{
    if (forced()) SKIP("the environment says how many flushes there are");
    const Dir dir("mark");
    fs::create_directories(dir.path);
    const std::string file = (dir.path / "shard").string(), left = (dir.path / "left").string();
    Shard::Settings settings;
    settings.log = true;
    settings.cache_mb = 8;
    uint64_t a = 0;
    {
        auto s = must(Shard::open(file, settings, MAKER));
        a = must(s->make("kept"));
        for (const char c: {'a', 'b', 'c'}) {
            must(s->send(a, {uint8_t(c)}));
            must(s->turn(1));
        }
        fs::copy_file(file, left);
        fs::copy_file(file + ".log", left + ".log");
    }
    {
        auto device = must(store::FileDevice::open(left, {}));
        LastPoint point(*device);
        CHECK(point.kind == LastPoint::Kind::UNFLUSHED);
        point.damage_all();
    }
    // Its log is gone too: an error, and no new one is made.
    fs::rename(left + ".log", left + ".away");
    for (int i = 0; i < 2; i++) CHECK_FALSE(Shard::open(left, settings, MAKER));
    CHECK_FALSE(fs::exists(left + ".log"));
    fs::rename(left + ".away", left + ".log");
    for (int i = 0; i < 2; i++) {
        auto s = must(Shard::open(left, settings, MAKER));
        CHECK(s->loss() == "");
        std::string t;
        must(s->look(a, [&](actors::Body& b) { t = static_cast<const Kept&>(b).text; }));
        CHECK(t == "abc");
    }
}

// The making of a shard was cut in its first commit: there is no log yet, and nothing to lose.
TEST_CASE("shard damage: a shard whose making was cut gets its log", "[shards]")
{
    const Dir dir("cut");
    fs::create_directories(dir.path);
    const std::string file = (dir.path / "shard").string();
    create_oltp_store(U8String(file), SWMRParams(4))->close();
    {
        auto device = must(store::FileDevice::open(file, {}));
        LastPoint(*device).damage_header();
    }
    CHECK_FALSE(open_oltp_store(U8String(file))->dropped_point().is_empty());
    Shard::Settings settings;
    settings.log = true;
    settings.cache_mb = 8;
    uint64_t a = 0;
    for (const std::string has: {"", "a"}) {
        auto s = must(Shard::open(file, settings, MAKER));
        CHECK(s->logged());
        if (!a) a = must(s->make("kept"));
        std::string t = "";
        if (!has.empty()) must(s->look(a, [&](actors::Body& b) { t = static_cast<const Kept&>(b).text; }));
        CHECK(t == has);
        must(s->send(a, {'a'}));
        must(s->turn(1));
    }
}
