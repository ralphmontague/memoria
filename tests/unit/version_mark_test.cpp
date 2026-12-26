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

// CtrBlock::version_mark of a container's root: another after each commit that changed the container, and the same after one that did not. What is computed
// from a container and kept apart (the incremental views' circuit) is told by it whether it is still true.

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/introspect/store/registry.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <map>
#include <optional>
#include <random>
#include <string>

#include <unistd.h>

using namespace memoria;

namespace {

using MapT = Map<BigInt, BigInt>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;

CtrID ctr_id(uint64_t n) {
    UID256 id(0x0fb9000000000000ull + n, 0x0fb9000000000001ull, 0x0fb9000000000001ull, 0x0fb9000000000001ull);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

template <typename Create, typename Open>
void marks(const std::string& path, Create&& create, Open&& open)
{
    introspect::store::init_memoria();
    constexpr uint64_t CTRS = 3;
    size_t changes = 0, idle = 0;
    for (uint64_t seed = 1; seed <= 6; seed++) {
        INFO("seed " << seed);
        std::mt19937_64 rng(seed);
        std::filesystem::remove(path);
        auto store = create();
        (void)store->write([&](auto& txn) {
            txn.set_consistency_point(ConsistencyPoint::YES);
            for (uint64_t c = 0; c < CTRS; c++) memoria::create<MapT>(txn, MapT(), ctr_id(c));
        });
        const auto mark = [&](uint64_t c) {
            auto map = find<MapT>(store->open(), ctr_id(c));
            return const_cast<ICtrApi<MapT, CoreApiProfile>&>(*map).root_block()->version_mark();
        };
        const auto less = [](const Hash128& a, const Hash128& b) { return std::pair(a.lo, a.hi) < std::pair(b.lo, b.hi); };
        std::map<Hash128, int, decltype(less)> seen[CTRS];
        Hash128 now[CTRS];
        for (uint64_t c = 0; c < CTRS; c++) seen[c][now[c] = mark(c)] = -1;
        for (int step = 0; step < 400; step++) {
            INFO("step " << step);
            const uint64_t c = rng() % CTRS;
            // The first stays in one block, the second has some levels.
            const int64_t keys = c == 0 ? 50 : c == 1 ? 100'000 : 2'000;
            const int n = c == 1 ? 500 : 1 + int(rng() % 3);
            (void)store->write([&](auto& txn) {
                txn.set_consistency_point(rng() % 2 ? ConsistencyPoint::YES : ConsistencyPoint::AUTO);
                auto map = find<MapT>(txn, ctr_id(c));
                for (int i = 0; i < n; i++) (void)map->upsert_key(int64_t(rng() % uint64_t(keys)), int64_t(rng()));
            });
            if (rng() % 10 == 0) {
                store->close();
                store = open();
            }
            for (uint64_t k = 0; k < CTRS; k++) {
                const auto is = mark(k);
                if (k != c) {
                    REQUIRE(is == now[k]);
                    idle++;
                    continue;
                }
                const auto [it, other] = seen[k].emplace(is, step);
                INFO("container " << k << " had this mark after step " << it->second);
                REQUIRE(other);
                now[k] = is;
                changes++;
            }
        }
        store->close();
    }
    std::filesystem::remove(path);
    CHECK(changes == 2400);
    CHECK(idle == 4800);
}

std::string path_of(const char* name) { return (std::filesystem::temp_directory_path() / (std::string("version-mark-") + name + "-" + std::to_string(::getpid()) + ".db")).string(); }

}

TEST_CASE("version marks: a container that changed has another, in an OLTP store", "[store][oltp][version-mark]")
{
    const auto path = path_of("oltp");
    marks(path, [&] { return create_oltp_store(U8String(path), SWMRParams(64)); }, [&] { return open_oltp_store(U8String(path), SWMRParams(64)); });
}

TEST_CASE("version marks: a container that changed has another, in an SWMR store", "[store][swmr][version-mark]")
{
    const auto path = path_of("swmr");
    marks(path, [&] { return create_swmr_store(U8String(path), SWMRParams(64)); }, [&] { return open_swmr_store(U8String(path), SWMRParams(64)); });
}
