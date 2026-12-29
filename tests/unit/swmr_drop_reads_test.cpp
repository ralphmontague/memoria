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

// A drop frees the leaves of a tree without reading them: they name no blocks, and a branch above them knows it by its level and its container's type.
// The leaves of a store's directory do name blocks, the roots of its containers.

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/memoria.hpp>
#include <memoria/store/device/block_device.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <span>
#include <string>
#include <vector>

using namespace memoria;

namespace {

using MapT = Map<BigInt, BigInt>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;
using StorePtr = SharedPtr<ISWMRStore<CoreApiProfile>>;
using enum ConsistencyPoint;

// What stays when a store is closed. It does not grow.
using Disk = std::vector<uint8_t>;

// Counts the reads.
class Counted final: public store::BlockDevice {
    store::RamDevice on_;
    uint64_t& reads_;

public:
    Counted(Disk& d, uint64_t& reads): on_(std::span<uint8_t>(d)), reads_(reads) {}

    size_t alignment() const noexcept override { return on_.alignment(); }
    uint64_t size() const noexcept override { return on_.size(); }
    std::string describe() const override { return "disk"; }
    Expected<void> read(uint64_t pos, std::span<uint8_t> out) override
    {
        reads_++;
        return on_.read(pos, out);
    }
    Expected<void> write(uint64_t pos, std::span<const uint8_t> in) override { return on_.write(pos, in); }
    Expected<void> barrier() override { return on_.barrier(); }
    Expected<void> grow(uint64_t size) override { return on_.grow(size); }
};

CtrID id_of(uint64_t n)
{
    CtrID id(1, 2, 3, n + 1);
    id.set_type(CtrID::Type::TYPE1);
    return id;
}

void fill(StorePtr& store, uint64_t ctr, int64_t entries, int64_t salt = 1)
{
    value_or_throw(store->write([&](auto& txn) {
        txn.set_consistency_point(YES);
        auto map = create(txn, MapT(), id_of(ctr));
        for (int64_t k = 0; k < entries; k++) map->upsert_key(k, k * salt);
    }));
}
void empty(StorePtr& store, int times)
{
    for (; times; times--) value_or_throw(store->write([](auto& txn) { txn.set_consistency_point(YES); }));
}
void check(StorePtr& store)
{
    std::string errors;
    store->check([&](CheckSeverity how, const U8String& message) { if (how == CheckSeverity::ERROR) errors += message.to_std_string() + "\n"; });
    CHECK(errors == "");
}

constexpr SWMRProfileKind KINDS[]{SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP};

}

// What a drop loses would fill the disk, which does not grow.
TEST_CASE("a drop and the removal of a range do not read the leaves", "[store][swmr][oltp]")
{
    InitMemoriaExplicit();
    constexpr int64_t ENTRIES = 200'000;                        // 3.2 MB, 800 leaves or more
    for (const auto kind: KINDS)
    {
        INFO("kind " << int(kind));
        Disk disk(24 << 20);
        uint64_t reads = 0;
        {
            StorePtr store = create_device_swmr_store(std::make_unique<Counted>(disk, reads), kind);
            fill(store, 0, 1000);
            store->close();
        }
        for (int round = 0; round < 20; round++)
        {
            INFO("round " << round);
            {
                StorePtr store = open_device_swmr_store(std::make_unique<Counted>(disk, reads), kind);
                fill(store, 1, ENTRIES);
                store->close();
            }
            StorePtr store = open_device_swmr_store(std::make_unique<Counted>(disk, reads), kind);
            REQUIRE(int64_t(find<MapT>(store->open(), id_of(1))->size()) == ENTRIES);
            reads = 0;
            const bool whole = round % 2;
            if (!whole) {
                // All but some at both ends: the leaves between go with the branches above them.
                value_or_throw(store->write([&](auto& txn) {
                    txn.set_consistency_point(YES);
                    find<MapT>(txn, id_of(1))->remove(10, ENTRIES - 10);
                }));
                const auto map = find<MapT>(store->open(), id_of(1));
                REQUIRE(map->size() == 20);
                CHECK(map->find(9)->is_found(9));
                CHECK(map->find(ENTRIES - 10)->is_found(ENTRIES - 10));
                CHECK_FALSE(map->find(10)->is_found(10));
            }
            value_or_throw(store->write([&](auto& txn) {
                txn.set_consistency_point(YES);
                REQUIRE(txn.drop_ctr(id_of(1)));
            }));
            // Where blocks have counters they go only here, with the last snapshot that has them.
            empty(store, 4);
            CHECK(reads < 100);                                 // the branches, 40 or so, and the store's own
            check(store);
            const auto last = store->open();
            CHECK(last->container_names() == std::vector{id_of(0)});
            CHECK(find<MapT>(last, id_of(0))->size() == 1000);
            store->close();
        }
    }
}

// The directory of so many containers is a tree with branches. Its blocks go when no snapshot has them, and with them what only they name.
TEST_CASE("snapshots of many containers leave nothing behind", "[store][swmr][oltp]")
{
    InitMemoriaExplicit();
    constexpr uint64_t MANY = 2000;                             // of a block each, 8 MB
    for (const auto kind: KINDS)
    {
        INFO("kind " << int(kind));
        Disk disk(64 << 20);
        uint64_t reads = 0;
        StorePtr store = create_device_swmr_store(std::make_unique<Counted>(disk, reads), kind);
        for (int round = 0; round < 4; round++)
        {
            INFO("round " << round);
            for (int64_t salt = 1; salt < 8; salt++) {
                value_or_throw(store->write([&](auto& txn) {
                    txn.set_consistency_point(YES);
                    for (uint64_t c = 0; c < MANY; c++) {
                        auto map = salt == 1 ? create(txn, MapT(), id_of(c)) : find<MapT>(txn, id_of(c));
                        for (int64_t k = 0; k < 3; k++) map->upsert_key(k, k * salt);
                    }
                }));
            }
            check(store);
            value_or_throw(store->write([&](auto& txn) {
                txn.set_consistency_point(YES);
                for (uint64_t c = 0; c < MANY; c++) REQUIRE(txn.drop_ctr(id_of(c)));
            }));
            empty(store, 4);
            check(store);
        }
        store->close();
    }
}
