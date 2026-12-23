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

// Updates of values alone. The branch nodes hold nothing of a Map's or a
// Vector's values, so an update leaves the path's copies as they are
// (ctr_update_entry2()), unless the new value splits a leaf. In every SWMR
// store kind: the old snapshot keeps its values, the new one has the
// model's, every key and position is found, check() is clean.

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/vector/vector_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/introspect/store/registry.hpp>
#include <memoria/store/device/block_device.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>

#include <catch2/catch_test_macros.hpp>

#include <map>
#include <random>
#include <string>
#include <vector>

using namespace memoria;

namespace {

using CtrID = ApiProfileCtrID<CoreApiProfile>;

constexpr SWMRProfileKind KINDS[] = {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP};

CtrID ctr_id(uint64_t n) {
    UID256 id(0x0fb5000000000000ull + n, 0x0fb5000000000001ull, 0x0fb5000000000001ull, 0x0fb5000000000001ull);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

std::string check(const SharedPtr<ISWMRStore<CoreApiProfile>>& st)
{
    std::string errors;
    st->check([&](CheckSeverity sev, const U8String& msg) {
        if (sev == CheckSeverity::ERROR) {
            errors += msg.to_std_string() + "; ";
        }
    });
    return errors;
}

std::string text(int64_t n, size_t size)
{
    std::string s = std::to_string(n) + ":";
    s.resize(std::max(size, s.size()), static_cast<char>('a' + n % 26));
    return s;
}

}

TEST_CASE("updates of a map's values leave its branch nodes right", "[store][swmr]")
{
    introspect::store::init_memoria();
    using MapT = Map<BigInt, BigInt>;
    constexpr int64_t SIZE = 100000;

    for (SWMRProfileKind kind: KINDS)
    {
        INFO("kind " << static_cast<int>(kind));
        store::AlignedBuffer region(64ull << 20);
        auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), 4ull << 20), kind);

        std::vector<int64_t> model(SIZE);
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = create(snp, MapT(), ctr_id(1));
            int64_t next = 0;
            map->append([&](auto& buf) {
                for (int64_t end = std::min(SIZE, next + 1000); next < end; next++) {
                    buf.keys().append(next * 2);
                    buf.values().append(int64_t{0});
                }
                return next == SIZE;
            });
            REQUIRE(map->tree_height() >= 3);
        }));

        // The leaves' first and last keys, where a wrong maximum would show.
        std::vector<int64_t> edges{0, SIZE - 1};
        {
            auto map = find<MapT>(st->open(), ctr_id(1));
            for (auto chunk = map->first_entry(); is_valid_chunk(chunk); chunk = chunk->next_chunk()) {
                const int64_t at = chunk->chunk_offset();
                edges.push_back(at);
                if (at) edges.push_back(at - 1);
            }
        }

        std::mt19937_64 rng(1);
        auto old = st->open();
        const auto old_model = model;
        for (int txn = 0; txn < 200; txn++) {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(txn % 7 ? ConsistencyPoint::NO : ConsistencyPoint::YES);
                auto map = find<MapT>(snp, ctr_id(1));
                for (int c = 0; c < 5; c++) {
                    const int64_t k = rng() % 2 ? edges[rng() % edges.size()] : static_cast<int64_t>(rng() % SIZE);
                    if (rng() % 2) {
                        map->with_value(k * 2, [](auto v) { return decltype(v){*v + 1}; });
                    }
                    else {
                        map->upsert_key(k * 2, model[k] + 1);
                    }
                    model[k]++;
                }
            }));
        }

        auto verify = [&](const auto& snp, const std::vector<int64_t>& expected) {
            auto map = find<MapT>(snp, ctr_id(1));
            REQUIRE(map->size() == static_cast<uint64_t>(SIZE));
            int64_t at = 0;
            bool same = true;
            map->for_each([&](auto k, auto v) { same = same && k == at * 2 && v == expected[at]; at++; });
            CHECK(same);
            for (int64_t k: edges) {
                auto ii = map->find(k * 2);
                REQUIRE(ii->is_found(k * 2));
                REQUIRE(ii->current_value() == expected[k]);
            }
        };
        verify(st->open(), model);
        verify(old, old_model);
        old.reset();
        const std::string errors = check(st);
        INFO(errors);
        REQUIRE(errors.empty());
        st->close();
    }
}

TEST_CASE("updates of values that split leaves, in a map and a vector", "[store][swmr]")
{
    introspect::store::init_memoria();
    using MapT = Map<Varchar, Varchar>;
    using VectorT = Vector<Varchar>;
    constexpr int64_t SIZE = 2000;

    for (SWMRProfileKind kind: KINDS)
    {
        INFO("kind " << static_cast<int>(kind));
        store::AlignedBuffer region(64ull << 20);
        auto st = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), 4ull << 20), kind);

        std::map<std::string, std::string> map_model;
        std::vector<std::string> vector_model;
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = create(snp, MapT(), ctr_id(2));
            auto vector = create(snp, VectorT(), ctr_id(3));
            for (int64_t c = 0; c < SIZE; c++) {
                const std::string v = text(c, 8);
                map->upsert_key(v, v);
                map_model[v] = v;
                vector_model.push_back(v);
            }
            int64_t next = 0;
            vector->append([&](auto& buf) {
                buf.append(vector_model[next++]);
                return next == SIZE;
            });
        }));

        std::mt19937_64 rng(2);
        for (int txn = 0; txn < 100; txn++) {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(txn % 7 ? ConsistencyPoint::NO : ConsistencyPoint::YES);
                auto map = find<MapT>(snp, ctr_id(2));
                auto vector = find<VectorT>(snp, ctr_id(3));
                for (int c = 0; c < 10; c++) {
                    const int64_t k = rng() % SIZE;
                    // From shorter than it was to a good part of a leaf.
                    const std::string v = text(k, rng() % 4 ? rng() % 30 : rng() % 1200);
                    map->upsert_key(text(k, 8), v);
                    map_model[text(k, 8)] = v;
                    vector->set(k, v);
                    vector_model[k] = v;
                }
            }));
        }

        auto snp = st->open();
        auto map = find<MapT>(snp, ctr_id(2));
        std::map<std::string, std::string> got;
        map->for_each([&](auto k, auto v) { got[std::string(k)] = std::string(v); });
        CHECK(got == map_model);
        for (const auto& [k, v]: map_model) {
            auto ii = map->find(k);
            REQUIRE(ii->is_found(k));
            REQUIRE(ii->current_value() == v);
        }
        auto vector = find<VectorT>(snp, ctr_id(3));
        REQUIRE(vector->size() == static_cast<uint64_t>(SIZE));
        for (int64_t c = 0; c < SIZE; c++) {
            REQUIRE(std::string(vector->get(c)) == vector_model[c]);
        }
        const std::string errors = check(st);
        INFO(errors);
        REQUIRE(errors.empty());
        map.reset(); vector.reset(); snp.reset();
        st->close();
    }
}
