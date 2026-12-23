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

// The roots of an OLTP store's hot containers in its superblocks
// (docs/hot-roots.md): the entries themselves, and a store of more
// containers than there are entries against a model.

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/introspect/store/registry.hpp>
#include <memoria/store/swmr/common/hot_roots.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstring>
#include <filesystem>
#include <map>
#include <random>
#include <string>
#include <vector>

#include <unistd.h>

using namespace memoria;

namespace {

using MapT = Map<BigInt, BigInt>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;
using Entries = std::map<int64_t, int64_t>;
using Model = std::map<uint64_t, Entries>;

CtrID ctr_id(uint64_t n) {
    UID256 id(0x0fb8000000000000ull + n, 0x0fb8000000000001ull, 0x0fb8000000000001ull, 0x0fb8000000000001ull);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

template <typename Snapshot>
void check_content(const Snapshot& snp, const Model& model)
{
    // The hot ones and the directory's, in the order of the IDs, each once.
    std::vector<CtrID> want;
    for (const auto& [n, entries]: model) {
        want.push_back(ctr_id(n));
    }
    std::sort(want.begin(), want.end());
    REQUIRE(snp->container_names() == want);
    for (const auto& [n, entries]: model) {
        Entries got;
        auto map = find<MapT>(snp, ctr_id(n));
        REQUIRE(map);
        map->for_each([&](auto k, auto v) { got[k] = v; });
        REQUIRE(got == entries);
    }
}

template <typename Store>
std::string errors_of(const Store& store)
{
    std::string errors;
    store->check([&](CheckSeverity sev, const U8String& msg) {
        if (sev == CheckSeverity::ERROR) errors += msg.to_std_string() + "; ";
    });
    return errors;
}

}

TEST_CASE("hot roots: the entries and their damage (H-L4)", "[store][hot-roots]")
{
    using Roots = SWMRHotRoots<uint64_t, UID256>;
    auto root = [](uint64_t n) { return ctr_id(n); };
    Roots roots;
    std::memset(static_cast<void*>(&roots), 0, sizeof(roots));
    CHECK(roots.problem().empty());
    CHECK(roots.find(1) == nullptr);
    for (uint64_t c = 1; c <= Roots::CAPACITY; c++) {
        CHECK_FALSE(roots.full());
        roots.add(c, root(c), Hash128{});
    }
    CHECK(roots.full());
    CHECK(roots.problem().empty());

    roots.remove(roots.find(3));
    CHECK(roots.find(3) == nullptr);
    CHECK(roots.size() == Roots::CAPACITY - 1);
    for (uint64_t c = 1; c <= Roots::CAPACITY; c++) {
        if (c != 3) {
            REQUIRE(roots.find(c));
            CHECK(roots.find(c)->root == root(c));
        }
    }
    roots.remove(&roots.entries().back());
    CHECK(roots.problem().empty());

    Roots twice = roots;
    twice.add(1, root(9), Hash128{});
    CHECK(twice.problem().find("twice") != std::string::npos);
    Roots no_root = roots;
    no_root.add(8, UID256{}, Hash128{});
    CHECK(no_root.problem().find("no root") != std::string::npos);
    Roots long_one = roots;
    const uint64_t size = Roots::CAPACITY + 1;
    std::memcpy(static_cast<void*>(&long_one), &size, sizeof(size));
    CHECK(long_one.problem().find("at most") != std::string::npos);
}

TEST_CASE("hot roots: a store of more containers than entries", "[store][oltp][hot-roots]")
{
    introspect::store::init_memoria();
    const auto path = (std::filesystem::temp_directory_path() / ("hot-roots-" + std::to_string(::getpid()) + ".db")).string();
    const auto copy = path + ".copy";
    for (uint64_t seed = 1; seed <= 4; seed++)
    {
        INFO("seed " << seed);
        std::mt19937_64 rng(seed);
        std::filesystem::remove(path);
        auto store = create_oltp_store(path, SWMRParams(64));
        Model head, durable;
        uint64_t next_ctr = 0;

        // Some containers change at a time, others later: they become hot
        // and go back.
        for (uint64_t commit = 0; commit < 500; commit++)
        {
            INFO("commit " << commit);
            const uint64_t phase = commit / 60;
            Model content = head;
            const bool cp = rng() % 4 == 0;
            const bool abort = rng() % 10 == 0;
            auto res = store->write([&](auto& ctx) {
                ctx.set_consistency_point(cp ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                if (content.size() < 20 && rng() % 6 == 0) {
                    const uint64_t n = ++next_ctr * 7919 % 1000;
                    create(ctx, MapT(), ctr_id(n));
                    content[n] = {};
                }
                if (content.size() > 9 && rng() % 25 == 0) {
                    auto ii = std::next(content.begin(), rng() % content.size());
                    CHECK(ctx.drop_ctr(ctr_id(ii->first)));
                    content.erase(ii);
                }
                for (uint64_t c = rng() % 4; c > 0 && !content.empty(); c--)
                {
                    const uint64_t at = rng() % 12 == 0 ? rng() : phase * 5 + rng() % 5;
                    auto ii = std::next(content.begin(), at % content.size());
                    auto map = find<MapT>(ctx, ctr_id(ii->first));
                    for (int k = 0; k < 5; k++) {
                        const int64_t key = rng() % 2000, value = rng();
                        map->upsert_key(key, value);
                        ii->second[key] = value;
                    }
                }
                if (abort) {
                    ctx.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
                }
            });
            REQUIRE(static_cast<bool>(res) == !abort);
            if (!abort) {
                head = content;
                if (cp) durable = head;
            }

            if (commit % 20 == 0) {
                check_content(store->open(), head);
                REQUIRE(errors_of(store) == "");
            }
            if (commit % 90 == 89)
            {
                // A crash: the last consistency point.
                std::filesystem::copy_file(path, copy, std::filesystem::copy_options::overwrite_existing);
                {
                    auto crashed = open_oltp_store(copy);
                    check_content(crashed->open(), durable);
                    CHECK(errors_of(crashed) == "");
                    crashed->close();
                }
                std::filesystem::remove(copy);
                store->copy_to(copy);
                {
                    auto copied = open_oltp_store(copy);
                    check_content(copied->open(), head);
                    CHECK(errors_of(copied) == "");
                    copied->close();
                }
                std::filesystem::remove(copy);
                // Nothing is known of the changes after an open.
                store->close();
                store = open_oltp_store(path);
                durable = head;
                check_content(store->open(), head);
            }
        }
        store->close();
        store.reset();
        std::filesystem::remove(path);
    }
}
