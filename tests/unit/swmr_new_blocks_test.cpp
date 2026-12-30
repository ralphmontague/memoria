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

// The list of a consistency point's new blocks in its header, and what an
// open makes of it (docs/oltp-single-flush-design.md, step F1). The tests
// turn a header into one that says that one flush followed all, and lose
// blocks of the image as a crash would (swmr_single_flush_test.cpp has the
// stores that write such headers). The laws: SF1 (the last point whole, or the
// one before), SF3 (the list is the difference of the two points; the store's
// check() compares them, here and in every other test of OLTP stores), SF4 (a
// point an open left never comes back), SF5 (it says so). And stores of format
// 13: they open, and once a commit has returned no slot is left that a build
// of that format would open.

#include <memoria/store/internal/writer.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/introspect/store/registry.hpp>
#include <memoria/profiles/impl/cow_lite_profile.hpp>
#include <memoria/store/device/block_device.hpp>
#include <memoria/store/swmr/common/superblock.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <cstring>
#include <functional>
#include <filesystem>
#include <fstream>
#include <unistd.h>
#include <map>
#include <random>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::store;

namespace {

using MapT       = Map<BigInt, BigInt>;
using CtrID      = ApiProfileCtrID<CoreApiProfile>;
using Entries    = std::map<int64_t, int64_t>;
using StoreP     = SharedPtr<IOLTPStore<CoreApiProfile>>;
using Superblock = SWMRSuperblock<CowLiteProfile>;
using Kind       = SWMRNewBlocks::Kind;
using Alc        = AllocationMetadata<CoreApiProfile>;

constexpr uint64_t RegionSize = 32ull << 20;
constexpr uint64_t Slot = 4096;

CtrID map_id() {
    UID256 id(0x0fb5000000000003ull, 0x0fb5000000000003ull, 0x0fb5000000000003ull, 0x0fb5000000000003ull);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

// A device's bytes: a store writes into them, and a copy taken meanwhile is
// what a crash leaves (the cache's dirty blocks are not in it).
struct Image {
    AlignedBuffer bytes{RegionSize};

    Image() { std::memset(bytes.data(), 0, RegionSize); }
    Image(const Image& other) { std::memcpy(bytes.data(), other.bytes.span().data(), RegionSize); }
    Image& operator=(const Image&) = delete;

    Superblock* slot(int n) { return ptr_cast<Superblock>(bytes.data() + n * Slot); }
    std::span<uint8_t> slot_bytes(int n) { return bytes.span().subspan(n * Slot, Slot); }

    int newer() {
        return slot(0)->consistency_point_sequence_id() > slot(1)->consistency_point_sequence_id() ? 0 : 1;
    }
    std::vector<SWMRNewBlocks::Entry> list() {
        const auto* blocks = slot(newer())->new_blocks();
        return blocks ? std::vector(blocks->entries().begin(), blocks->entries().end())
                      : std::vector<SWMRNewBlocks::Entry>{};
    }
    // The last point's header as if one flush had followed all, or as if
    // the blocks had been flushed before it.
    void as_one_flush(Kind kind = Kind::UNFLUSHED)
    {
        const int n = newer();
        REQUIRE(slot(n)->new_blocks());
        const SWMRNewBlocks blocks = *slot(n)->new_blocks();
        slot(n)->set_new_blocks(blocks, kind);
        Superblock::seal(slot_bytes(n));
    }
    // What a build of format 13 left: no list, the older number.
    void as_version_13()
    {
        for (int n = 0; n < 2; n++) {
            auto* sb = slot(n);
            std::memset(sb->metadata().data() + Superblock::NEW_BLOCKS_OFFSET, 0, SWMRNewBlocks::SIZE);
            // set_reclamation() gives the version of the mode it is given.
            sb->set_reclamation(SWMRReclamation::COUNTERS);
            const uint64_t v13 = sb->version();
            REQUIRE(v13 == 13);
            sb->set_reclamation(SWMRReclamation::QUEUE);
            auto raw = slot_bytes(n);
            uint64_t v14 = sb->version();
            REQUIRE(v14 == 14);
            // The version's field, after two magics and the profile's hash.
            constexpr size_t at = 2 * sizeof(UUID) + sizeof(uint64_t);
            REQUIRE(std::memcmp(raw.data() + at, &v14, 8) == 0);
            std::memcpy(raw.data() + at, &v13, 8);
            Superblock::seal(raw);
        }
    }
};

StoreP create_store(Image& img, const SWMRParams& params = SWMRParams()) {
    return create_oltp_store(std::make_unique<RamDevice>(img.bytes.span()), params);
}

StoreP open_store(Image& img, const SWMRParams& params = SWMRParams()) {
    return open_oltp_store(std::make_unique<RamDevice>(img.bytes.span()), params);
}

Entries read(const StoreP& st)
{
    Entries out;
    auto snp = st->open();
    auto map = find<MapT>(snp, map_id());
    REQUIRE(map);
    map->for_each([&](auto k, auto v) { out[k] = v; });
    return out;
}

std::string check(const StoreP& st)
{
    std::string errors;
    st->check([&](CheckSeverity sev, const U8String& msg) {
        if (sev == CheckSeverity::ERROR) errors += msg.to_std_string() + "; ";
    });
    return errors;
}

void commit(const StoreP& st, ConsistencyPoint cp, Entries& model, int seed, int keys)
{
    value_or_throw(st->write([&](auto& snp) {
        snp.set_consistency_point(cp);
        auto map = find<MapT>(snp, map_id());
        for (int64_t k = 0; k < keys; k++) {
            const int64_t key = (k * 7919 + seed * 104729) % 20000;
            map->upsert_key(key, key + seed);
            model[key] = key + seed;
        }
    }));
}

void create_map(const StoreP& st)
{
    value_or_throw(st->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        create(snp, MapT(), map_id());
    }));
}

// A store of two points, `before` the first one's and `last` the second's,
// with commits without a point between them; the image at each of the two.
struct Two {
    Image first, second;
    Entries before, last;
};

std::unique_ptr<Two> two_points(int keys = 5)
{
    introspect::store::init_memoria();
    auto two = std::make_unique<Two>();
    Image img;
    auto st = create_store(img);
    create_map(st);
    Entries model;
    commit(st, ConsistencyPoint::YES, model, 1, 3000);
    commit(st, ConsistencyPoint::YES, model, 2, 5);
    two->before = model;
    std::memcpy(two->first.bytes.data(), img.bytes.data(), RegionSize);
    commit(st, ConsistencyPoint::NO, model, 3, keys);
    commit(st, ConsistencyPoint::NO, model, 4, keys);
    commit(st, ConsistencyPoint::YES, model, 5, keys);
    two->last = model;
    std::memcpy(two->second.bytes.data(), img.bytes.data(), RegionSize);
    st->close();
    return two;
}

// The store goes on, and what it wrote stays after an open.
void goes_on(Image& img, StoreP st, Entries model)
{
    for (int c = 20; c < 26; c++) {
        commit(st, c % 3 ? ConsistencyPoint::NO : ConsistencyPoint::YES, model, c, 50);
        CHECK(check(st) == "");
    }
    st->close();
    auto again = open_store(img);
    CHECK(again->dropped_point().is_empty());
    CHECK(read(again) == model);
    CHECK(check(again) == "");
    again->close();
}

}

TEST_CASE("new blocks: the header lists the difference of the last two points", "[store][swmr][oltp][new-blocks]")
{
    introspect::store::init_memoria();
    // With no cache a block may be written, and gone from memory, before its
    // commit.
    for (uint64_t cache: {uint64_t{64} << 20, uint64_t{0}})
    {
        INFO("cache of " << cache);
        Image img;
        auto st = create_store(img, SWMRParams().cache_size(cache));
        create_map(st);
        Entries model;
        commit(st, ConsistencyPoint::YES, model, 1, 5000);

        std::mt19937 rnd(7);
        size_t listed = 0, without = 0;
        std::vector<decltype(st->open())> readers;
        for (int c = 2; c < 300; c++)
        {
            const int r = int(rnd() % 100);
            const int keys = r < 3 ? 8000 : int(1 + rnd() % 8);
            if (r < 60) {
                commit(st, ConsistencyPoint::NO, model, c, keys);
            }
            else if (r < 85) {
                commit(st, ConsistencyPoint::YES, model, c, keys);
            }
            else if (r < 92) {
                // The head made a point under an open writer, which then commits.
                value_or_throw(st->write([&](auto& snp) {
                    snp.set_consistency_point(ConsistencyPoint::NO);
                    auto map = find<MapT>(snp, map_id());
                    map->upsert_key(c, c);
                    st->flush_head();
                    map->upsert_key(c + 1, c);
                    model[c] = c;
                    model[c + 1] = c;
                }));
            }
            else {
                // A point prepared and rolled back.
                auto snp = ::memoria::store::internal::begin(*st);
                find<MapT>(snp, map_id())->upsert_key(1, -c);
                ::memoria::store::internal::prepare(snp, ConsistencyPoint::YES);
                ::memoria::store::internal::rollback(snp);
            }
            // A reader holds blocks back, and lets them go.
            if (r % 10 == 0) readers.push_back(st->open());
            if (readers.size() > 3) readers.erase(readers.begin());

            INFO("commit " << c);
            REQUIRE(check(st) == "");
            (img.slot(img.newer())->new_blocks() ? listed : without)++;
        }
        readers.clear();
        CHECK(read(st) == model);
        st->close();
        // Both ways were taken.
        CHECK(listed > 100);
        CHECK(without > 3);
    }
}

TEST_CASE("new blocks: a point of one flush is taken whole", "[store][swmr][oltp][new-blocks]")
{
    auto two = two_points();
    Image img(two->second);
    REQUIRE(img.list().size() > 3);
    img.as_one_flush();

    auto st = open_store(img);
    CHECK(st->dropped_point().is_empty());
    CHECK(read(st) == two->last);
    CHECK(check(st) == "");
    goes_on(img, st, two->last);
}

// The point, or its header, may be in the disk's cache only: a process that
// died, not the machine. Nobody hears of it before a flush.
TEST_CASE("new blocks: an open flushes the point it takes", "[store][swmr][oltp][new-blocks]")
{
    auto two = two_points();
    for (bool one_flush: {false, true})
    {
        INFO("one flush: " << one_flush);
        Image img(two->second);
        img.as_one_flush(one_flush ? Kind::UNFLUSHED : Kind::FLUSHED);
        auto* device = new CrashDevice(img.bytes.span(), 0);
        auto st = open_oltp_store(BlockDevicePtr(device), SWMRParams());
        // The one operation of an open is that flush.
        CHECK(device->operations() == 1);
        st->close();
    }
}

TEST_CASE("new blocks: a block that was not written leaves the point before", "[store][swmr][oltp][new-blocks]")
{
    auto two = two_points();
    const auto list = two->second.list();
    REQUIRE(list.size() > 3);

    for (size_t c = 0; c < list.size(); c++)
    {
        const auto alc = Alc::from_raw(list[c].block);
        const size_t pos = alc.position() * Slot, size = alc.size1() * Slot;
        INFO("block " << c << " of " << list.size() << " at " << pos << ", " << size << " bytes");
        for (int how = 0; how < 4; how++)
        {
            INFO("lost in the way " << how);
            Image img(two->second);
            img.as_one_flush();
            uint8_t* block = img.bytes.data() + pos;
            switch (how) {
            case 0:         // what was there before the point's writes
                std::memcpy(block, two->first.bytes.data() + pos, size);
                break;
            case 1:
                std::memset(block, 0, size);
                break;
            case 2:         // a write torn in the middle
                std::memset(block + size / 2, 0xA5, size - size / 2);
                break;
            case 3: {       // another block, good by itself
                const auto other = Alc::from_raw(list[(c + 1) % list.size()].block);
                std::memcpy(block, two->second.bytes.data() + other.position() * Slot, std::min<size_t>(size, other.size1() * Slot));
                break;
            }
            }

            {
                // An inspection reads the point before and writes nothing.
                Image same(img);
                auto look = open_store(img, SWMRParams().inspect());
                CHECK_FALSE(look->dropped_point().is_empty());
                CHECK(read(look) == two->before);
                look->close();
                CHECK(std::memcmp(same.bytes.data(), img.bytes.data(), RegionSize) == 0);
            }

            auto st = open_store(img);
            CHECK_FALSE(st->dropped_point().is_empty());
            CHECK(read(st) == two->before);
            CHECK(check(st) == "");

            // SF4: the block turns up after all, and another crash. The
            // point stays left.
            {
                Image later(img);
                std::memcpy(later.bytes.data() + pos, two->second.bytes.data() + pos, size);
                auto after = open_store(later);
                CHECK(read(after) == two->before);
                after->close();
                // Nothing was committed: each open says it anew, until a
                // commit takes the slot.
                for (int again = 0; again < 2; again++) {
                    after = open_store(later);
                    CHECK_FALSE(after->dropped_point().is_empty());
                    CHECK(read(after) == two->before);
                    after->close();
                }
                Entries model = two->before;
                after = open_store(later);
                commit(after, ConsistencyPoint::YES, model, 77, 2);
                after->close();
                after = open_store(later);
                CHECK(after->dropped_point().is_empty());
                CHECK(read(after) == model);
                after->close();
            }
            goes_on(img, st, two->before);
        }
    }
}

// The store grew for the point, and the crash lost the file's new size.
TEST_CASE("new blocks: a point of a larger store than there is leaves the point before", "[store][swmr][oltp][new-blocks]")
{
    auto two = two_points();
    Image img(two->second);
    img.as_one_flush();
    const int n = img.newer();
    img.slot(n)->set_file_size(RegionSize + (1 << 20));
    Superblock::seal(img.slot_bytes(n));

    auto st = open_store(img);
    CHECK_FALSE(st->dropped_point().is_empty());
    CHECK(read(st) == two->before);
    goes_on(img, st, two->before);
}

TEST_CASE("new blocks: a point flushed before its header is never left", "[store][swmr][oltp][new-blocks]")
{
    auto two = two_points();
    // A damaged leaf: found when it is read, as before the list.
    for (const auto& entry: two->second.list())
    {
        Image img(two->second);
        img.as_one_flush(Kind::FLUSHED);
        const auto alc = Alc::from_raw(entry.block);
        img.bytes.data()[alc.position() * Slot + 200] ^= 0xFF;
        std::string error;
        try {
            auto st = open_store(img, SWMRParams().inspect());
            CHECK(st->dropped_point().is_empty());
            try {
                error = check(st);
            }
            catch (const std::exception& ex) {
                error = ex.what();
            }
            st->close();
        }
        catch (const std::exception& ex) {
            error = ex.what();
        }
        INFO("block at " << alc.position() * Slot);
        CHECK(error != "");
    }
}

// A header names its superblock by a position. A lost write leaves another
// snapshot's superblock there, whole, with a tree that passes every check.
TEST_CASE("new blocks: a header slot whose superblock is another snapshot's", "[store][swmr][oltp][new-blocks]")
{
    auto two = two_points();
    Image img(two->second);
    const int n = img.newer();
    const uint64_t last = img.slot(n)->superblock_file_pos(), before = img.slot(1 - n)->superblock_file_pos();
    REQUIRE(last != before);
    const auto copy = [&](uint64_t to, uint64_t from) {
        std::memcpy(img.bytes.data() + to, two->second.bytes.data() + from, Slot);
    };

    SECTION("the last point: it opened as the one before, and said nothing")
    {
        img.as_one_flush(Kind::FLUSHED);
        copy(last, before);
        for (const bool inspect: {false, true}) {
            std::string error;
            try {
                open_store(img, inspect ? SWMRParams().inspect() : SWMRParams())->close();
            }
            catch (const std::exception& ex) {
                error = ex.what();
            }
            INFO(error);
            CHECK(error.find("has the superblock of snapshot") != std::string::npos);
        }
    }
    SECTION("the last point of one flush: the one before is taken")
    {
        img.as_one_flush();
        copy(last, before);
        auto st = open_store(img);
        CHECK_FALSE(st->dropped_point().is_empty());
        CHECK(read(st) == two->before);
        goes_on(img, st, two->before);
    }
    SECTION("the one before: it is left out")
    {
        copy(before, last);
        auto st = open_store(img);
        CHECK(read(st) == two->last);
        // One descriptor of a snapshot: with two of them the snapshot was
        // its own parent, and one of them was never deleted.
        const auto path = std::filesystem::temp_directory_path() / fmt::format("memoria-new-blocks-{}.mma", ::getpid());
        {
            std::ofstream out(path, std::ios::binary);
            out.write(ptr_cast<const char>(img.bytes.data()), RegionSize);
        }
        auto view = open_lite_swmr_store(path.string(), SWMRParams().inspect());
        CHECK(view->history_info().size() == 1);
        view->close();
        view.reset();
        std::filesystem::remove(path);
        goes_on(img, st, two->last);
    }
}

TEST_CASE("new blocks: a point with no point before it is an error when it is not whole", "[store][swmr][oltp][new-blocks]")
{
    auto two = two_points();
    Image img(two->second);
    img.as_one_flush();
    const auto alc = Alc::from_raw(img.list()[0].block);
    std::memset(img.bytes.data() + alc.position() * Slot, 0, Slot);
    std::memset(img.slot_bytes(1 - img.newer()).data(), 0, Slot);

    std::string error;
    try {
        open_store(img)->close();
    }
    catch (const std::exception& ex) {
        error = ex.what();
    }
    INFO(error);
    CHECK(error.find("no point before it") != std::string::npos);
}

TEST_CASE("new blocks: more than the header has room for", "[store][swmr][oltp][new-blocks]")
{
    auto two = two_points(4000);
    CHECK(two->second.slot(two->second.newer())->new_blocks() == nullptr);
    Image img(two->second);
    auto st = open_store(img);
    CHECK(read(st) == two->last);
    CHECK(check(st) == "");
    goes_on(img, st, two->last);
}

TEST_CASE("new blocks: a store of format 13 opens and goes over", "[store][swmr][oltp][new-blocks]")
{
    auto two = two_points();
    Image old(two->second);
    old.as_version_13();
    REQUIRE(old.list().empty());

    {
        Image img(old);
        auto st = open_store(img);
        CHECK(read(st) == two->last);
        CHECK(check(st) == "");
        // An open alone changes nothing: the older build still reads it.
        CHECK(img.slot(0)->version() == 13);
        CHECK(img.slot(1)->version() == 13);
        goes_on(img, st, two->last);
    }

    // A point that is only prepared may be rolled back, or a crash may leave
    // it to be dropped: the slot of the one before is not touched.
    {
        Image img(old);
        const int last = img.newer();
        const std::vector<uint8_t> slot(img.slot_bytes(last).begin(), img.slot_bytes(last).end());
        auto same = [&] { return std::ranges::equal(slot, img.slot_bytes(last)); };
        auto st = open_store(img);
        {
            auto snp = ::memoria::store::internal::begin(*st);
            find<MapT>(snp, map_id())->upsert_key(1, -1);
            ::memoria::store::internal::prepare(snp, ConsistencyPoint::YES);
            CHECK(img.newer() != last);
            CHECK(same());
            {
                Image crashed(img);
                auto back = open_store(crashed, SWMRParams().rollback_last_consistency_point());
                CHECK(read(back) == two->last);
                goes_on(crashed, back, two->last);
            }
            ::memoria::store::internal::rollback(snp);
            CHECK(same());
        }
        {
            Image crashed(img);
            auto back = open_store(crashed);
            CHECK(read(back) == two->last);
            back->close();
        }
        goes_on(img, st, two->last);
        CHECK(img.slot(0)->version() == 14);
        CHECK(img.slot(1)->version() == 14);
    }

    // A crash at each operation of the first commit after the open. Once it
    // has returned, no slot of format 13 is left: a build that knows only
    // that one would open an older point and write over the last one.
    for (int by_head = 0; by_head < 2; by_head++)
    {
        // The first operation is the open's flush.
        for (uint64_t k = 2; ; k++)
        {
            INFO("crash at " << k << (by_head ? ", flush_head()" : ", a commit"));
            CrashDevice* device = new CrashDevice(old.bytes.span(), k);
            Entries after = two->last;
            bool returned = false;
            std::vector<uint8_t> killed, lost;
            {
                StoreP st;
                try {
                    st = open_oltp_store(BlockDevicePtr(device), SWMRParams());
                    commit(st, by_head ? ConsistencyPoint::NO : ConsistencyPoint::YES, after, 9, 5);
                    if (by_head) st->flush_head();
                    returned = !device->crashed();
                }
                catch (const std::exception&) {}
                REQUIRE(st);
                killed = device->survivor(CrashDevice::Mode::kill);
                lost   = device->survivor(CrashDevice::Mode::lose);
                try { st.reset(); } catch (...) {}
            }
            for (auto* bytes: {&killed, &lost})
            {
                Image img;
                std::memcpy(img.bytes.data(), bytes->data(), std::min<size_t>(bytes->size(), RegionSize));
                if (returned) {
                    CHECK(img.slot(0)->version() == 14);
                    CHECK(img.slot(1)->version() == 14);
                }
                auto st = open_store(img);
                const Entries now = read(st);
                CHECK((now == after || (!returned && now == two->last)));
                CHECK(check(st) == "");
                st->close();
            }
            if (returned) {
                CHECK(k > 5);
                break;
            }
        }
    }
}

// docs/confirmed-points-design.md, 5: the slot of the point before the last
// is left as it is while the last one is not confirmed.
TEST_CASE("new blocks: a store of format 13 whose commits are confirmed later", "[store][swmr][oltp][new-blocks][confirmed]")
{
    const bool by_head = GENERATE(false, true);
    INFO("flush_head() " << by_head);
    auto two = two_points();
    Image img(two->second);
    img.as_version_13();
    const int last = img.newer();
    const std::vector<uint8_t> slot(img.slot_bytes(last).begin(), img.slot_bytes(last).end());

    const auto params = SWMRParams().confirmed_apart();
    auto st = open_store(img, params);
    st->set_cp_timeout(-1);
    CHECK(read(st) == two->last);
    REQUIRE(st->confirm(st->open()->snapshot_id()));

    auto point = [&](Entries& model, int seed) {
        commit(st, by_head ? ConsistencyPoint::NO : ConsistencyPoint::YES, model, seed, 5);
        if (by_head) CHECK(st->flush_head());
    };
    Entries model = two->last;
    point(model, 9);
    CHECK(img.newer() == 1 - last);
    CHECK(img.slot(1 - last)->version() == 14);
    CHECK(std::ranges::equal(slot, img.slot_bytes(last)));
    {
        // The new point is lost: the one before it is there.
        Image crashed(img);
        std::memset(crashed.slot_bytes(1 - last).data(), 0, Slot);
        auto back = open_store(crashed, params);
        CHECK(read(back) == two->last);
        CHECK(check(back) == "");
        back->close();
    }
    {
        // Taken back.
        Image crashed(img);
        auto back = open_store(crashed, params);
        CHECK(read(back) == model);
        const auto went = back->go_back();
        REQUIRE(went);
        CHECK(*went);
        CHECK(read(back) == two->last);
        CHECK(check(back) == "");
        back->close();
    }
    // The second point takes the slot.
    REQUIRE(st->confirm(st->open()->snapshot_id()));
    point(model, 10);
    CHECK(img.newer() == last);
    CHECK(img.slot(0)->version() == 14);
    CHECK(img.slot(1)->version() == 14);
    REQUIRE(st->confirm(st->open()->snapshot_id()));
    st->close();
    auto again = open_store(img);
    CHECK(read(again) == model);
    CHECK(check(again) == "");
    again->close();
}

namespace {

// Reads of one block fail, `left` times.
class UnreadableDevice final: public BlockDevice {
    RamDevice device_;
    uint64_t at_;
    int& left_;
public:
    UnreadableDevice(Image& img, uint64_t at, int& left): device_(img.bytes.span()), at_(at), left_(left) {}
    size_t alignment() const noexcept override { return DEVICE_ALIGNMENT; }
    uint64_t size() const noexcept override { return device_.size(); }
    std::string describe() const override { return "unreadable"; }
    Expected<void> read(uint64_t pos, std::span<uint8_t> out) override {
        if (left_ && pos <= at_ && at_ < pos + out.size()) {
            left_--;
            return make_error(ErrorCode::IO, "a bad sector");
        }
        return device_.read(pos, out);
    }
    Expected<void> write(uint64_t pos, std::span<const uint8_t> in) override { return device_.write(pos, in); }
    Expected<void> barrier() override { return device_.barrier(); }
    Expected<void> grow(uint64_t size) override { return device_.grow(size); }
};

}

// A read that fails is no sign of a point that never ended: the open left the
// last point for it, and the commit was gone with an error that came once.
TEST_CASE("new blocks: a block of the last point can't be read at the open", "[store][swmr][oltp][new-blocks]")
{
    const bool apart = GENERATE(false, true);
    INFO("confirmed apart: " << apart);
    auto two = two_points();
    Image img(two->second);
    img.as_one_flush();
    const auto list = img.list();
    REQUIRE(list.size() > 2);
    const auto params = SWMRParams().confirmed_apart(apart);
    for (const auto& entry: list)
    {
        const uint64_t at = uint64_t(Alc::from_raw(entry.block).position()) * Slot;
        INFO("the block at " << at);
        Image now(img);
        int left = 1;
        std::string error;
        try { open_oltp_store(std::make_unique<UnreadableDevice>(now, at, left), params); }
        catch (const std::exception& e) { error = e.what(); }
        CHECK(left == 0);
        CHECK(error.find("a bad sector") != std::string::npos);
        CHECK(error.find("nothing has been changed") != std::string::npos);
        CHECK(std::memcmp(now.bytes.data(), img.bytes.data(), RegionSize) == 0);
        // It can be read now.
        auto st = open_oltp_store(std::make_unique<UnreadableDevice>(now, at, left), params);
        CHECK(st->dropped_point().is_empty());
        CHECK(read(st) == two->last);
        st->close();
    }
    // It never can, and the owner does without that point.
    int left = 1000;
    const uint64_t at = uint64_t(Alc::from_raw(list[0].block).position()) * Slot;
    auto st = open_oltp_store(std::make_unique<UnreadableDevice>(img, at, left),
                              SWMRParams().rollback_last_consistency_point());
    CHECK(read(st) == two->before);
    left = 0;
    CHECK(check(st) == "");
    st->close();
}

// The head of a store is committed, and so is a copy's: the mark of its
// two-phase prepare went with the copy, which nobody could open.
TEST_CASE("new blocks: a copy of a point that was prepared in two phases", "[store][swmr][oltp][new-blocks]")
{
    introspect::store::init_memoria();
    const bool compact = GENERATE(false, true);
    INFO("compaction: " << compact);
    Image img;
    auto st = create_store(img);
    create_map(st);
    Entries model;
    auto snp = ::memoria::store::internal::begin(*st);
    find<MapT>(snp, map_id())->upsert_key(1, 2);
    model[1] = 2;
    ::memoria::store::internal::prepare_two_phase(snp, UUID(5, 6));
    ::memoria::store::internal::commit(snp);
    snp.reset();
    const auto path = std::filesystem::temp_directory_path() / ("two-phase-copy-" + std::to_string(::getpid()));
    std::filesystem::remove(path);
    st->copy_to(U8String(path.string()), compact);
    auto copy = open_oltp_store(U8String(path.string()));
    CHECK(read(copy) == model);
    CHECK(check(copy) == "");
    copy->close();
    copy.reset();
    std::filesystem::remove(path);
}
