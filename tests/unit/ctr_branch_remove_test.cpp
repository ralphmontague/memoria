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

// Entries removed from full branch nodes. A branch node of a multimap knows by
// a run-length coded bitmap which of its children begin a key: a value longer
// than a leaf has leaves of its own. An entry removed from inside of a run
// can make the bitmap longer, and a full node had no room for that: a panic.
// Such a node is split.

#include <memoria/api/common/ctr_compose.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/introspect/store/registry.hpp>
#include <memoria/store/device/block_device.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>

#include <catch2/catch_test_macros.hpp>

#include <limits>
#include <map>
#include <random>
#include <string>
#include <vector>

using namespace memoria;

namespace {

using MultimapT = Multimap<BigInt, UTinyInt>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;
using Model = std::map<int64_t, std::vector<uint8_t>>;

CtrID ctr_id()
{
    UID256 id(0x0fb5000000000001ull, 0x0fb5000000000001ull, 0x0fb5000000000001ull, 0x0fb5000000000001ull);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

Model read(auto& c)
{
    Model out;
    for (auto cur = ctr::lower_bound(*c, std::numeric_limits<int64_t>::min()); cur; cur.advance()) {
        auto& to = out[int64_t(cur.key())];
        for (const auto& part: cur.run().spans()) {
            const auto bytes = part.storage();
            to.insert(to.end(), bytes.begin(), bytes.end());
        }
    }
    return out;
}

// Values of no bytes to some leaves, their lengths in patterns: runs of a kind, then of another.
struct Load {
    std::mt19937_64 rnd;
    size_t leaf;
    Model model;
    size_t kind[4]{};

    size_t length(int64_t key)
    {
        if (key % 97 == 0) {
            for (size_t& k: kind) {
                k = rnd() % 5;
            }
        }
        return kind[size_t(key) % 4] * leaf + rnd() % 8;
    }

    void put(auto& c, int64_t key)
    {
        std::vector<uint8_t> v(length(key), uint8_t(key));
        c->upsert(key, Span<const uint8_t>(v.data(), v.size()));
        model[key] = std::move(v);
    }

    void change(auto& c, int64_t most)
    {
        const int64_t at = int64_t(rnd() % size_t(most));
        switch (rnd() % 4) {
            case 0:
                put(c, at);
                break;
            case 1:
                c->remove(at);
                model.erase(at);
                break;
            case 2: {
                const int64_t to = at + 1 + int64_t(rnd() % 12);
                c->remove_all(at, to);
                model.erase(model.lower_bound(at), model.lower_bound(to));
                break;
            }
            default:
                for (int64_t k = at; k < at + 6; k++) {
                    put(c, k);
                }
        }
    }
};

}

std::string check(auto& store)
{
    std::string errors;
    store->check([&](CheckSeverity sev, const U8String& msg) {
        if (sev == CheckSeverity::ERROR) {
            errors += msg.to_std_string() + "; ";
        }
    });
    return errors;
}

TEST_CASE("entries removed from full branch nodes, a store in memory", "[multimap][memory]")
{
    introspect::store::init_memoria();
    for (uint64_t seed = 1; seed <= 12; seed++) {
        INFO("seed " << seed);
        auto store = create_memory_store();
        value_or_throw(store->write([&](auto& snp) {
            auto c = create(snp, MultimapT(), ctr_id());
            const size_t block = seed % 2 ? 1024 : 4096;
            c->set_new_block_size(int32_t(block));
            Load load{std::mt19937_64(seed), block / 2, {}};
            const int64_t most = 4000;
            for (int64_t k = 0; k < most; k++) {
                load.put(c, k);
            }
            for (int i = 0; i < 12000; i++) {
                load.change(c, most);
            }
            CHECK(read(c) == load.model);
        }));
        CHECK(check(store) == "");
    }
}

// Some changes a commit: the nodes are those of an older snapshot too, and are copied.
TEST_CASE("entries removed from full branch nodes, stores in a file", "[multimap][store][swmr]")
{
    introspect::store::init_memoria();
    for (const SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP}) {
        INFO("kind " << int(kind));
        store::AlignedBuffer region(512ull << 20);
        auto store = create_device_swmr_store(std::make_unique<store::RamDevice>(region.span(), 4ull << 20), kind);
        Load load{std::mt19937_64(uint64_t(kind) + 1), 3500, {}};
        const int64_t most = 5000;
        value_or_throw(store->write([&](auto& snp) {
            auto c = create(snp, MultimapT(), ctr_id());
            for (int64_t k = 0; k < most; k++) {
                load.put(c, k);
            }
        }));
        for (int i = 0; i < 40; i++) {
            value_or_throw(store->write([&](auto& snp) {
                auto c = find<MultimapT>(snp, ctr_id());
                for (int j = 0; j < 200; j++) {
                    load.change(c, most);
                }
            }));
        }
        auto c = find<MultimapT>(store->open(), ctr_id());
        CHECK(read(c) == load.model);
        CHECK(check(store) == "");
    }
}
