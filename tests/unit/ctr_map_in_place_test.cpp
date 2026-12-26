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

// Map of numbers in the memory store: inserts and updates in place and the
// point reads without an iterator (containers/map/container/map_cr_api.hpp,
// ctr_find_in_place()), against std::map. A debug build also checks every
// insert in place where it is made (ctr_check_in_place()).

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <random>

using namespace memoria;

namespace {

using MapT  = Map<BigInt, BigInt>;
using Model = std::map<int64_t, int64_t>;

UID256 map_id() {
    UID256 id(77, 77, 77, 77);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

// Every key of the model, its neighbours and the ends: get(), contains() and
// find() agree with the model; the entries, their count and their places too.
void check_reads(const auto& map, const Model& model)
{
    size_t wrong = 0;
    auto probe = [&](int64_t key) {
        const auto ii = model.find(key);
        const bool there = ii != model.end();
        const auto got = ctr::get(map, key);
        const auto chunk = map->find(key);
        wrong += got.has_value() != there || (there && *got != ii->second);
        wrong += ctr::contains(map, key) != there;
        wrong += chunk->is_found(key) != there;
        wrong += there && static_cast<int64_t>(chunk->entry_offset()) < 0;
    };

    probe(std::numeric_limits<int64_t>::min());
    probe(std::numeric_limits<int64_t>::max());
    probe(0);
    for (const auto& [key, value]: model) {
        probe(key - 1);
        probe(key);
        probe(key + 1);
    }
    CHECK(wrong == 0);

    CHECK(static_cast<size_t>(map->size()) == model.size());
    Model entries;
    map->for_each([&](auto k, auto v) { entries.emplace(k, v); });
    CHECK(entries == model);

    // The places come from the sums the inserts carried up the branches.
    size_t misplaced = 0;
    int64_t at = 0;
    for (const auto& [key, value]: model) {
        if (at % 37 == 0) {
            misplaced += map->seek_entry(at)->current_key() != key;
            misplaced += static_cast<int64_t>(map->find(key)->entry_offset()) != at;
        }
        at++;
    }
    CHECK(misplaced == 0);
}

void change(auto& map, Model& model, std::mt19937_64& rng, int ops, int64_t range)
{
    size_t wrong = 0;
    for (int c = 0; c < ops; c++)
    {
        const int64_t key = static_cast<int64_t>(rng() % static_cast<uint64_t>(2 * range)) - range;
        if (rng() % 4 == 0) {
            wrong += map->remove_key(key) != (model.erase(key) == 1);
        }
        else {
            const int64_t value = static_cast<int64_t>(rng());
            const bool there = model.contains(key);
            wrong += map->upsert_key(key, value) != there;
            model[key] = value;
        }
    }
    CHECK(wrong == 0);
}

}

TEST_CASE("Map of numbers: point operations in place agree with the model", "[ctr-api][map]")
{
    for (int block_size: {1024, 4096, 8192})
    {
        INFO("block size " << block_size);
        std::mt19937_64 rng(static_cast<uint64_t>(block_size));
        auto store = create_memory_store();

        Model first;
        const auto first_id = value_or_throw(store->write([&](auto& snp) {
            auto map = create(snp, MapT(), map_id());
            map->set_new_block_size(block_size);
            check_reads(map, first);        // empty

            map->upsert_key(5, 50);
            first[5] = 50;
            check_reads(map, first);        // a leaf that is the root

            // New ends: the maximum of every branch above changes.
            for (int64_t c = 1; c <= 600; c++) {
                for (int64_t key: {c * 100'000, -c * 100'000}) {
                    CHECK_FALSE(map->upsert_key(key, c));
                    first[key] = c;
                }
            }
            check_reads(map, first);

            change(map, first, rng, 20'000, 30'000);
            check_reads(map, first);
            snp.set_as_master();
            return snp.snapshot_id();
        }));

        // The next snapshot shares every block with the first: the first
        // change of a leaf copies its path, the next ones are in place. The
        // first snapshot does not see them.
        Model second = first;
        const auto second_id = value_or_throw(store->write([&](auto& snp) {
            auto map = find<MapT>(snp, map_id());
            check_reads(map, second);
            change(map, second, rng, 5'000, 30'000);
            check_reads(map, second);
            snp.set_as_master();
            return snp.snapshot_id();
        }));

        check_reads(find<MapT>(store->find(first_id), map_id()), first);
        check_reads(find<MapT>(store->find(second_id), map_id()), second);
    }
}
