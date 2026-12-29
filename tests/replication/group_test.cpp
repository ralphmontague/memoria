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

// A group of one server (memoria/replication/group.hpp) under power cuts.

#include <memoria/replication/group.hpp>

#include <memoria/core/error_adapters.hpp>
#include <memoria/introspect/store/registry.hpp>

#include "power_cut_disk.hpp"
#include "seeds.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <map>
#include <random>
#include <vector>

using namespace memoria;
using namespace memoria::replication;
using test::Disk;
using test::DiskDevice;
using test::Raw;

namespace {

using Octets = std::vector<uint8_t>;

constexpr uint64_t MB = 1ull << 20;
const Group::Settings SETTINGS{1, 8};

std::unique_ptr<Group> open(Disk& disk, bool fresh, const State& state)
{
    introspect::store::init_memoria();
    return value_or_throw(Group::open(std::make_unique<DiskDevice>(disk), fresh, state, SETTINGS));
}

struct Flushes {
    explicit Flushes(bool one) { ::setenv("MEMORIA_SWMR_SINGLE_FLUSH", one ? "1" : "0", 1); }
    ~Flushes() { ::unsetenv("MEMORIA_SWMR_SINGLE_FLUSH"); }
};

// What the state has, and its last two points, as its store keeps them.
struct Store {
    std::vector<std::pair<uint8_t, Octets>> had;
    struct Point { State state; size_t had; };
    std::vector<Point> points;
};

}

// After any cut the entries that were confirmed are there, each once and in
// their order, for a state at its last point or at the one before.
TEST_CASE("group: a cut at every operation", "[replication]")
{
    size_t cuts = 0, before = 0, lost = 0, dropped = 0;
    for (const uint64_t seed: seeds(24))
    {
        const Flushes flushes(seed % 4 != 0);
        std::vector<std::pair<uint8_t, Octets>> confirmed;       // by all the openings
        std::optional<std::pair<uint8_t, Octets>> under_way;
        std::mt19937_64 rnd(seed);
        Store st;
        st.points = {{Group::first_state(SETTINGS), 0}};
        auto disk = std::make_unique<Disk>(Raw(4 * MB, 0));
        { open(*disk, true, st.points.back().state); }
        for (int opening = 0; opening < 30; opening++)
        {
            INFO("seed " << seed << ", opening " << opening);
            if (rnd() % 8) disk->cut_at = disk->operations + 1 + rnd() % 60;
            try {
                // The store may have lost its last point.
                if (st.points.size() > 1 && rnd() % 3 == 0) {
                    st.points.pop_back();
                    before++;
                }
                st.had.resize(st.points.back().had);
                auto g = open(*disk, false, st.points.back().state);
                lost += !g->loss().empty();
                while (true) {
                    const auto ahead = value_or_throw(g->peek());
                    std::optional<std::pair<uint8_t, Octets>> sees;
                    if (ahead) sees.emplace(ahead->kind, Octets(ahead->bytes.begin(), ahead->bytes.end()));
                    const auto e = value_or_throw(g->next());
                    REQUIRE(bool(e) == sees.has_value());
                    if (!e) break;
                    st.had.emplace_back(e->kind, Octets(e->bytes.begin(), e->bytes.end()));
                    REQUIRE(st.had.back() == *sees);
                    CHECK(g->state().index == e->index);
                }
                if (under_way && st.had.size() == confirmed.size() + 1) confirmed.push_back(*under_way);
                under_way.reset();
                REQUIRE(st.had == confirmed);
                for (uint64_t n = rnd() % 20; n; n--)
                {
                    Octets bytes(rnd() % 3 ? rnd() % 200 : rnd() % 9000);
                    for (auto& b: bytes) b = uint8_t(rnd());
                    under_way.emplace(uint8_t(rnd() % 3), bytes);
                    const uint64_t begin = g->begin();
                    value_or_throw(g->add(under_way->first, bytes));
                    dropped += g->begin() > begin;
                    st.had.push_back(*under_way);
                    confirmed.push_back(*under_way);
                    under_way.reset();
                    if (rnd() % 5 == 0) {
                        const State s = g->state();
                        if (s.index > st.points.back().state.index) st.points.push_back({s, st.had.size()});
                        if (st.points.size() > 2) st.points.erase(st.points.begin());
                        g->point(s);
                    }
                }
            }
            catch (const std::exception& e) {
                INFO(e.what());
                REQUIRE(disk->cut);
            }
            if (disk->cut) {
                cuts++;
                std::vector<char> kept(disk->pending.size());
                for (char& f: kept) f = rnd() % 3 != 0;
                disk = std::make_unique<Disk>(disk->after(kept));
            }
            else {
                disk->cut_at = 0;
            }
        }
    }
    if (std::getenv("MEMORIA_TEST_SEED")) return;
    CAPTURE(cuts, before, lost, dropped);
    CHECK(cuts > 200);
    CHECK(before > 50);
    CHECK(lost > 20);
    CHECK(dropped > 50);
}

TEST_CASE("group: what is refused", "[replication]")
{
    Disk disk(Raw(4 * MB, 0));
    const State first = Group::first_state(SETTINGS);
    const Octets one{1, 2, 3};
    {
        auto g = open(disk, true, first);
        CHECK(has_error_code(g->add(KIND_BEGIN, one).error(), ErrorCode::INVALID_ARGUMENT));
        value_or_throw(g->add(1, one));
        disk.cut_at = disk.operations + 1;
        CHECK_FALSE(g->add(1, one));
        // The entry may be on the disk, and is not confirmed. The disk works
        // again, and the group writes nothing more.
        disk.go_on();
        const uint64_t operations = disk.operations;
        CHECK_FALSE(value_or_throw(g->peek()));
        CHECK_FALSE(value_or_throw(g->next()));
        CHECK(has_error_code(g->add(1, one).error(), ErrorCode::CONFLICT));
        CHECK(disk.operations == operations);
    }
    auto g = open(disk, false, first);
    const auto early = g->add(1, one);          // before what the state lacks
    REQUIRE_FALSE(early);
    CHECK(has_error_code(early.error(), ErrorCode::INVALID_ARGUMENT));
    CHECK(value_or_throw(g->next())->bytes.size() == 3);
}

// An error that leaves the log's store as it was.
TEST_CASE("group: no room for an entry", "[replication]")
{
    Disk disk(Raw(4 * MB, 0));
    disk.most = 6 * MB;
    const State first = Group::first_state(SETTINGS);
    const Octets one{1, 2, 3};
    uint64_t has = 0;
    {
        auto g = open(disk, true, first);
        has = value_or_throw(g->add(1, one));
        CHECK_FALSE(g->add(1, Octets(8 * MB, 7)));
        CHECK_FALSE(value_or_throw(g->next()));
        CHECK(g->state().index == has);
        const auto after = g->add(1, one);
        REQUIRE_FALSE(after);
        CHECK(has_error_code(after.error(), ErrorCode::CONFLICT));
    }
    auto g = open(disk, false, first);
    CHECK(value_or_throw(g->next())->index == has);
    CHECK_FALSE(value_or_throw(g->next()));
    CHECK(value_or_throw(g->add(2, one)) > has);
}

// The entries after the last point but one stay, also when the last one is
// lost with the store's newest commit.
TEST_CASE("group: what the log keeps", "[replication]")
{
    Disk disk(Raw(4 * MB, 0));
    const Octets one{1, 2, 3};
    std::vector<State> points{Group::first_state(SETTINGS)};
    const auto turn = [&](Group& g) {               // a point, and the entry whose commit drops
        value_or_throw(g.add(1, one));
        points.push_back(g.state());
        g.point(points.back());
        value_or_throw(g.add(1, one));
    };
    const auto keeps_after = [&](size_t back) { return points[points.size() - 1 - back].index + 1; };
    {
        auto g = open(disk, true, points.back());
        const uint64_t begin = g->begin();
        value_or_throw(g->add(1, one));
        CHECK(g->begin() == begin);
        for (int i = 0; i < 5; i++) {
            turn(*g);
            CHECK(g->begin() == keeps_after(1));
        }
        const uint64_t before = g->begin();
        g->point(points.back());                    // the same one once more
        value_or_throw(g->add(1, one));
        CHECK(g->begin() == before);
    }
    points.pop_back();
    auto g = open(disk, false, points.back());
    CHECK(value_or_throw(g->next())->index > points.back().index);
    while (value_or_throw(g->next())) {}
    turn(*g);
    CHECK(g->begin() == keeps_after(1));
    turn(*g);
    CHECK(g->begin() == keeps_after(1));
}
