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

// Commits that are confirmed later (docs/confirmed-points-design.md): the
// laws CP1 to CP5 there.

#include <memoria/store/internal/writer.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/fibers/fibers.hpp>
#include <memoria/introspect/store/registry.hpp>
#include <memoria/profiles/impl/cow_lite_profile.hpp>
#include <memoria/store/device/block_device.hpp>
#include <memoria/store/swmr/common/oltp_reader_hub.hpp>
#include <memoria/store/swmr/common/superblock.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>

#include "power_cut_disk.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace memoria;
using namespace memoria::store;
using test::Disk;
using test::DiskDevice;
using test::Raw;
namespace writer = ::memoria::store::internal;

namespace {

using MapT       = Map<BigInt, BigInt>;
using CtrID      = ApiProfileCtrID<CoreApiProfile>;
using SnapshotID = ApiProfileSnapshotID<CoreApiProfile>;
using Entries    = std::map<int64_t, int64_t>;
using Superblock = SWMRSuperblock<CowLiteProfile>;
using StoreP     = SharedPtr<IOLTPStore<CoreApiProfile>>;
using SnapshotP  = SharedPtr<ISWMRStoreReadOnlySnapshot<CoreApiProfile>>;
using enum ConsistencyPoint;

constexpr uint64_t KB = 1ull << 10, MB = 1ull << 20;

CtrID map_id() {
    UID256 id(0x0fb6000000000005ull, 0x0fb6000000000005ull, 0x0fb6000000000005ull, 0x0fb6000000000005ull);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

SWMRParams params(uint64_t cache = 64 * MB) {
    return SWMRParams().cache_size(cache).confirmed_apart();
}

StoreP open_store(Disk& disk, const SWMRParams& p = params()) {
    return open_oltp_store(std::make_unique<DiskDevice>(disk), p);
}

void begin_store(const StoreP& st, bool apart = true)
{
    st->set_cp_timeout(-1);
    SnapshotID id;
    value_or_throw(st->write([&](auto& snp) {
        snp.set_consistency_point(YES);
        create(snp, MapT(), map_id());
        id = snp.snapshot_id();
    }));
    if (apart) {
        // A new store's own first commit is confirmed.
        REQUIRE(st->unconfirmed() == 1);
        REQUIRE(st->confirm(id));
    }
}

// Its first commit has the map, empty, and is confirmed.
StoreP create_store(Disk& disk, const SWMRParams& p = params())
{
    introspect::store::init_memoria();
    auto st = create_oltp_store(std::make_unique<DiskDevice>(disk), p);
    begin_store(st, p.is_confirmed_apart());
    return st;
}

Entries read(const SnapshotP& snp)
{
    Entries out;
    find<MapT>(snp, map_id())->for_each([&](auto k, auto v) { out[k] = v; });
    return out;
}

Entries head(const StoreP& st) { return read(st->open()); }
Entries confirmed(const StoreP& st) { return read(value_or_throw(st->open_confirmed())); }

std::string check(const StoreP& st)
{
    std::string errors;
    st->check([&](CheckSeverity sev, const U8String& msg) {
        if (sev == CheckSeverity::ERROR) errors += msg.to_std_string() + "; ";
    });
    return errors;
}

template <typename Snp>
void change(Snp& snp, Entries& model, int seed, int keys)
{
    auto map = find<MapT>(snp, map_id());
    for (int64_t k = 0; k < keys; k++) {
        const int64_t key = (k * 7919 + seed * 104729) % 20000;
        map->upsert_key(key, key + seed);
        model[key] = key + seed;
    }
}

SnapshotID commit(const StoreP& st, ConsistencyPoint cp, Entries& model, int seed, int keys = 5)
{
    SnapshotID id;
    value_or_throw(st->write([&](auto& snp) {
        snp.set_consistency_point(cp);
        change(snp, model, seed, keys);
        id = snp.snapshot_id();
    }));
    return id;
}

template <typename T>
std::string error_of(const Expected<T>& r) {
    return r ? std::string("no error") : memoria::to_string(r.error());
}

template <typename Fn>
std::string error_in(Fn&& fn)
{
    try {
        fn();
        return "no error";
    }
    catch (const std::exception& e) {
        return e.what();
    }
}

bool has(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

// What a crash leaves with every write that was not flushed lost, or kept.
Raw lost(const Disk& d) { return d.after(std::vector<char>(d.pending.size(), 0)); }
Raw kept(const Disk& d) { return d.after(std::vector<char>(d.pending.size(), 1)); }

}

TEST_CASE("oltp confirmed: without the mode nothing changes", "[store][swmr][oltp][confirmed]")
{
    Disk disk(Raw(4 * MB, 0));
    auto st = create_store(disk, SWMRParams());
    Entries model;
    const auto id = commit(st, YES, model, 1);
    CHECK(st->unconfirmed() == 0);
    CHECK(has(error_of(st->confirm(id)), "SWMRParams::confirmed_apart()"));
    CHECK(has(error_of(st->go_back()), "SWMRParams::confirmed_apart()"));
    CHECK(has(error_of(st->open_confirmed()), "SWMRParams::confirmed_apart()"));
    CHECK(has(error_of(st->open_point()), "SWMRParams::confirmed_apart()"));
    CHECK(has(error_of(st->show()), "SWMRParams::confirmed_apart()"));
    commit(st, NO, model, 2);
    CHECK(st->flush_head());
    commit(st, YES, model, 3);
    commit(st, YES, model, 4);
    CHECK(head(st) == model);
    st->close();
    CHECK(has(error_of(st->confirm(id)), "clos"));
}

TEST_CASE("oltp confirmed: only an OLTP store has it", "[store][swmr][oltp][confirmed]")
{
    introspect::store::init_memoria();
    const auto path = std::filesystem::temp_directory_path() / ("confirmed-swmr-" + std::to_string(::getpid()));
    std::filesystem::remove(path);
    const U8String name(path.string());
    CHECK(has(error_in([&]{ create_lite_swmr_store(name, SWMRParams(16).confirmed_apart()); }), "in an OLTP store only"));
    std::filesystem::remove(path);
    create_lite_swmr_store(name, SWMRParams(16))->close();
    CHECK(has(error_in([&]{ open_lite_swmr_store(name, SWMRParams().confirmed_apart()); }), "in an OLTP store only"));
    open_lite_swmr_store(name)->close();
    std::filesystem::remove(path);
}

TEST_CASE("oltp confirmed: a point waits for the one before it", "[store][swmr][oltp][confirmed]")
{
    Disk disk(Raw(4 * MB, 0));
    auto st = create_store(disk);
    CHECK(st->unconfirmed() == 0);
    Entries model;
    const auto first = commit(st, YES, model, 1);
    const Entries at_first = model;
    CHECK(st->unconfirmed() == 1);
    CHECK(confirmed(st).empty());
    CHECK(head(st) == at_first);

    // CP5: a refused point changes nothing, and the writer goes on.
    {
        auto w = writer::begin(*st);
        change(w, model, 2, 5);
        for (auto cp: {YES, FULL}) {
            CHECK(has(error_in([&]{ writer::prepare(w, cp); }), "not confirmed"));
            CHECK(has(error_in([&]{ writer::commit(w, cp); }), "not confirmed"));
        }
        const UUID mark(1, 2);
        CHECK(has(error_in([&]{ writer::prepare_two_phase(w, mark); }), "not confirmed"));
        change(w, model, 3, 5);
        writer::commit(w, NO);
    }
    const uint64_t barriers = disk.barriers;
    CHECK(has(error_in([&]{ st->flush_head(); }), "not confirmed"));
    CHECK(has(error_in([&]{ st->flush(); }), "not confirmed"));
    // The thresholds make none either, nor does a store whose commits are
    // points by default.
    st->set_cp_snapshot_threshold(1);
    commit(st, AUTO, model, 4);
    st->set_async(false);
    const auto last = commit(st, AUTO, model, 5);
    st->set_async(true);
    CHECK(disk.barriers == barriers);
    CHECK(st->unconfirmed() == 4);
    CHECK(head(st) == model);
    CHECK(check(st) == "");

    // The commits up to the point: the next one may be made.
    REQUIRE(st->confirm(first));
    CHECK(confirmed(st) == at_first);
    CHECK(st->unconfirmed() == 3);
    CHECK(st->flush_head());
    CHECK_FALSE(st->flush_head());
    CHECK(disk.barriers == barriers + 1);
    REQUIRE(st->confirm(last));
    REQUIRE(st->confirm(last));
    CHECK(has(error_of(st->confirm(first)), "does not wait"));
    CHECK(st->unconfirmed() == 0);
    CHECK(confirmed(st) == model);
    st->set_cp_snapshot_threshold(1);
    commit(st, AUTO, model, 6);
    CHECK(disk.barriers == barriers + 2);
    CHECK(check(st) == "");
}

TEST_CASE("oltp confirmed: a refused two-phase prepare leaves no mark", "[store][swmr][oltp][confirmed]")
{
    Disk disk(Raw(4 * MB, 0));
    auto st = create_store(disk);
    Entries model;
    const auto first = commit(st, YES, model, 1);
    {
        auto w = writer::begin(*st);
        change(w, model, 2, 5);
        CHECK(has(error_in([&]{ writer::prepare_two_phase(w, UUID(1, 2)); }), "not confirmed"));
        REQUIRE(st->confirm(first));
        writer::commit(w, YES);
    }
    // An open asks nobody about a transaction in doubt.
    Disk after(lost(disk));
    auto again = open_store(after);
    CHECK(head(again) == model);
}

namespace {

// Where the last point is, when the commits after `R` are taken back.
enum class Point { BEFORE, AT, AFTER, NEXT };

const char* name_of(Point p) {
    return p == Point::BEFORE ? "before R" : p == Point::AT ? "at R" : p == Point::AFTER ? "after R" : "R is the one before";
}

}

TEST_CASE("oltp confirmed: commits are taken back", "[store][swmr][oltp][confirmed]")
{
    // A small cache writes blocks of the dropped commits before a point does.
    const uint64_t cache = GENERATE(uint64_t(64 * MB), uint64_t(256 * KB));
    const Point where = GENERATE(Point::BEFORE, Point::AT, Point::AFTER, Point::NEXT);
    INFO("the last point is " << name_of(where) << ", a cache of " << cache);
    Disk disk(Raw(4 * MB, 0));
    auto st = create_store(disk, params(cache));

    Entries model;
    SnapshotID id = commit(st, YES, model, 1, 3000);
    REQUIRE(st->confirm(id));
    const Entries old = model;
    const SnapshotP old_reader = st->open();

    for (int c = 2; c < 6; c++) id = commit(st, NO, model, c, 200);
    if (where == Point::NEXT) id = commit(st, YES, model, 6, 200);
    if (where == Point::BEFORE) {
        st->flush_head();
        REQUIRE(st->confirm(id));
        id = commit(st, NO, model, 6, 200);
    }
    if (where == Point::AT) st->flush_head();
    REQUIRE(st->confirm(id));
    const Entries at = model;
    const SnapshotP reader = st->open();

    std::vector<SnapshotID> gone;
    for (int c = 10; c < 20; c++) gone.push_back(commit(st, NO, model, c, 300));
    if (where == Point::AFTER || where == Point::NEXT) CHECK(st->flush_head());
    for (int c = 20; c < 30; c++) gone.push_back(commit(st, NO, model, c, 300));
    CHECK(head(st) == model);
    CHECK(st->unconfirmed() == 20);

    const auto back = st->go_back();
    INFO(error_of(back));
    REQUIRE(back);
    CHECK(*back);
    // CP4.
    CHECK(st->unconfirmed() == 0);
    CHECK(head(st) == at);
    CHECK(confirmed(st) == at);
    CHECK(check(st) == "");
    CHECK_FALSE(*st->go_back());
    for (const auto& g: gone) {
        CHECK(has(error_of(st->confirm(g)), "does not wait"));
    }

    // The point after R is gone from the disk, R's or an older one is there.
    {
        Disk crashed(lost(disk));
        auto again = open_store(crashed, params(cache));
        const Entries found = head(again);
        CHECK((found == at || (found == old && where == Point::AFTER) || (where == Point::BEFORE && found != model)));
        CHECK(check(again) == "");
    }

    // What R has that the last point has not is known where R is that point:
    // one flush, else two.
    model = at;
    const uint64_t barriers = disk.barriers;
    REQUIRE(st->confirm(commit(st, YES, model, 39)));
    CHECK(disk.barriers - barriers == (where == Point::AT || where == Point::NEXT ? 1 : 2));

    // New commits use the blocks again; the readers do not notice (CP2).
    for (int c = 40; c < 80; c++)
    {
        id = commit(st, c % 7 == 0 ? YES : NO, model, c, 400);
        if (c % 7 == 0) CHECK(check(st) == "");
        REQUIRE(st->confirm(id));
    }
    CHECK(head(st) == model);
    CHECK(read(old_reader) == old);
    CHECK(read(reader) == at);
    st->flush_head();
    CHECK(check(st) == "");
    Disk crashed(lost(disk));
    auto again = open_store(crashed, params(cache));
    CHECK(head(again) == model);
    CHECK(check(again) == "");
}

// What only a commit that waits reaches is not used again: it may be the
// one that is confirmed next.
TEST_CASE("oltp confirmed: each commit that waits is kept whole", "[store][swmr][oltp][confirmed]")
{
    Disk disk(Raw(4 * MB, 0));
    auto st = create_store(disk, params(256 * KB));
    Entries model;
    std::vector<std::pair<SnapshotID, Entries>> commits;
    for (int c = 0; c < 24; c++) {
        const auto id = commit(st, NO, model, c, 300);
        commits.emplace_back(id, model);
        if (c == 5) st->flush_head();
    }
    CHECK(check(st) == "");
    for (const auto& [id, entries]: commits) {
        REQUIRE(st->confirm(id));
        CHECK(confirmed(st) == entries);
    }
    CHECK(check(st) == "");
    // And what no commit that waits needs is given back.
    for (int c = 0; c < 6; c++) REQUIRE(st->confirm(commit(st, YES, model, 100, 0)));
    CHECK(st->eviction_queue_blocks() <= 40);
}

TEST_CASE("oltp confirmed: when commits can't be taken back", "[store][swmr][oltp][confirmed]")
{
    Disk disk(Raw(4 * MB, 0));
    auto st = create_store(disk);
    Entries model;
    REQUIRE(st->confirm(commit(st, YES, model, 1)));
    const Entries at = model;
    commit(st, NO, model, 2);
    commit(st, YES, model, 3);

    // CP5.
    auto unchanged = [&] {
        CHECK(st->unconfirmed() == 2);
        CHECK(head(st) == model);
        CHECK(confirmed(st) == at);
        CHECK(check(st) == "");
    };
    {
        auto reader = st->open();
        CHECK(has(error_of(st->go_back()), "somebody reads it"));
        CHECK(read(reader) == model);
    }
    unchanged();
    {
        auto w = writer::begin(*st);
        CHECK(has(error_of(st->go_back()), "write transaction"));
        writer::rollback(w);
    }
    unchanged();
    // The writers are not shut out by a refusal.
    commit(st, NO, model, 4);
    REQUIRE(st->go_back());
    CHECK(head(st) == at);
}

// The next writer takes over what the last one knew, by its commit's number.
TEST_CASE("oltp confirmed: a number is not given twice", "[store][swmr][oltp][confirmed]")
{
    Disk disk(Raw(4 * MB, 0));
    auto st = create_store(disk);
    Entries model;
    REQUIRE(st->confirm(commit(st, YES, model, 1)));
    std::set<uint64_t> numbers;
    uint64_t last = 0;
    const Entries at = model;
    for (int round = 0; round < 5; round++)
    {
        for (int c = 0; c <= round; c++) {
            commit(st, NO, model, 10 + c);
            const uint64_t number = st->open()->sequence_id();
            CHECK(number > last);
            last = number;
        }
        REQUIRE(*st->go_back());
        model = at;
        CHECK(head(st) == at);
    }
    // Nor does the store hold blocks for them.
    for (int c = 0; c < 6; c++) REQUIRE(st->confirm(commit(st, YES, model, 100, 40)));
    CHECK(st->eviction_queue_blocks() <= 40);
}

TEST_CASE("oltp confirmed: the file grew in a commit that is taken back", "[store][swmr][oltp][confirmed]")
{
    Disk disk(Raw(2 * MB, 0));
    disk.most = 32 * MB;
    auto st = create_store(disk, params(MB));
    Entries model;
    REQUIRE(st->confirm(commit(st, YES, model, 1)));
    const uint64_t before = disk.now.size();
    for (int round = 0; round < 3; round++)
    {
        Entries at = model;
        for (int c = 0; c < 8; c++) commit(st, c == 4 ? YES : NO, model, c + 7 * round, 9000);
        CHECK(disk.now.size() > before);
        if (round == 0) {
            // A copy is of the confirmed commit, and of its size.
            const auto path = std::filesystem::temp_directory_path() / ("confirmed-size-" + std::to_string(::getpid()));
            std::filesystem::remove(path);
            st->copy_to(U8String(path.string()), false);
            CHECK(std::filesystem::file_size(path) == before);
            std::filesystem::remove(path);
        }
        REQUIRE(*st->go_back());
        CHECK(head(st) == at);
        CHECK(check(st) == "");
        model = at;
        // The room is found again, and the file does not grow each time.
        REQUIRE(st->confirm(commit(st, YES, model, 90 + round, 2000)));
        CHECK(check(st) == "");
    }
    CHECK(disk.now.size() <= 24 * MB);
    Disk crashed(lost(disk));
    auto again = open_store(crashed);
    CHECK(head(again) == model);
    CHECK(check(again) == "");
}

TEST_CASE("oltp confirmed: an open", "[store][swmr][oltp][confirmed]")
{
    Disk disk(Raw(4 * MB, 0));
    auto st = create_store(disk);
    Entries model;
    const auto first = commit(st, YES, model, 1);
    const Entries at = model;
    REQUIRE(st->confirm(first));
    const auto second = commit(st, YES, model, 2);
    const Entries last = model;
    commit(st, NO, model, 3);

    SECTION("the last point is confirmed after it") {
        Disk after(lost(disk));
        auto again = open_store(after);
        CHECK(again->unconfirmed() == 1);
        CHECK(head(again) == last);
        CHECK(confirmed(again) == at);
        CHECK(has(error_in([&]{ again->flush_head(); commit(again, YES, model, 5); }), "not confirmed"));
        REQUIRE(again->confirm(second));
        model = last;
        commit(again, YES, model, 6);
        CHECK(head(again) == model);
        CHECK(check(again) == "");
    }
    SECTION("or taken back") {
        Disk after(lost(disk));
        auto again = open_store(after);
        REQUIRE(*again->go_back());
        CHECK(head(again) == at);
        CHECK(check(again) == "");
        CHECK_FALSE(*again->go_back());
        model = at;
        commit(again, YES, model, 6);
        CHECK(check(again) == "");
        // A crash behind it: the point that was taken back does not return.
        Disk once_more(lost(after));
        auto third = open_store(once_more);
        CHECK(head(third) == model);
        CHECK(confirmed(third) == at);
    }
    SECTION("a close makes no point over one that is not confirmed") {
        st->close();
        Disk after(lost(disk));
        auto again = open_store(after);
        CHECK(head(again) == last);
        CHECK(again->unconfirmed() == 1);
        CHECK(confirmed(again) == at);
    }
    SECTION("a close makes one over a confirmed one") {
        REQUIRE(st->confirm(second));
        st->close();
        Disk after(lost(disk));
        auto again = open_store(after);
        CHECK(head(again) == model);
        CHECK(confirmed(again) == last);
        CHECK(check(again) == "");
    }
    SECTION("an inspection and a store without the mode") {
        st->close();
        Disk after(kept(disk));
        {
            auto ro = open_store(after, params().inspect());
            CHECK(head(ro) == last);
            CHECK(ro->unconfirmed() == 0);
        }
        auto plain = open_store(after, SWMRParams());
        CHECK(head(plain) == last);
        commit(plain, YES, model, 7);
        commit(plain, YES, model, 8);
    }
}

TEST_CASE("oltp confirmed: the place of a commit", "[store][swmr][oltp][confirmed]")
{
    Disk disk(Raw(4 * MB, 0));
    auto st = create_store(disk);
    Entries model;
    const auto placed = [&](ConsistencyPoint cp, const SWMRPlace& place) {
        SnapshotID id;
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(cp);
            change(snp, model, int(place.number), 5);
            CHECK(snp.place() < place);             // its parent's
            REQUIRE(snp.set_place(place));
            CHECK(snp.place() == place);
            id = snp.snapshot_id();
        }));
        return id;
    };
    const auto last = [](const StoreP& s) { return s->open()->place(); };
    const auto sure = [](const StoreP& s) { return value_or_throw(s->open_confirmed())->place(); };
    CHECK(last(st) == SWMRPlace{});

    const uint64_t large = uint64_t(-1);
    REQUIRE(st->confirm(placed(YES, {1, 1})));
    // A commit keeps the one it was made with.
    {
        auto snp = ::memoria::store::internal::begin(*st);
        REQUIRE(snp->set_place({1, 1}));
        ::memoria::store::internal::commit(snp, NO);
        CHECK(error_of(snp->set_place({9, 9})) != "");
        CHECK(last(st) == SWMRPlace{1, 1});
        REQUIRE(st->confirm(snp->snapshot_id()));
    }
    // One that is given none has its parent's.
    REQUIRE(st->confirm(commit(st, NO, model, 50)));
    CHECK(last(st) == SWMRPlace{1, 1});
    placed(NO, {1, 2});
    placed(YES, {2, large});
    CHECK(last(st) == SWMRPlace{2, large});
    CHECK(sure(st) == SWMRPlace{1, 1});
    const auto point = [](const StoreP& s) { return value_or_throw(s->open_point())->place(); };
    CHECK(point(st) == SWMRPlace{2, large});
    placed(NO, {3, 1});
    CHECK(point(st) == SWMRPlace{2, large});
    CHECK(last(st) == SWMRPlace{3, 1});

    SECTION("a return has the one of the commit that it returns to") {
        REQUIRE(*st->go_back());
        CHECK(last(st) == SWMRPlace{1, 1});
        CHECK(check(st) == "");
        CHECK(point(st) == SWMRPlace{1, 1});
        REQUIRE(st->confirm(placed(YES, {3, 2})));
        CHECK(last(st) == SWMRPlace{3, 2});
    }
    SECTION("an open finds the places of both points") {
        Disk after(kept(disk));
        auto again = open_store(after);
        CHECK(last(again) == SWMRPlace{2, large});
        CHECK(point(again) == SWMRPlace{2, large});
        CHECK(sure(again) == SWMRPlace{1, 1});
        CHECK(check(again) == "");
        REQUIRE(*again->go_back());
        CHECK(last(again) == SWMRPlace{1, 1});
    }
    SECTION("a copy has it") {
        const bool compaction = GENERATE(false, true);
        const auto path = std::filesystem::temp_directory_path() / ("placed-copy-" + std::to_string(::getpid()));
        std::filesystem::remove(path);
        st->copy_to(U8String(path.string()), compaction);
        {
            auto copy = open_oltp_store(U8String(path.string()), params());
            CHECK(last(copy) == SWMRPlace{1, 1});
            CHECK(sure(copy) == SWMRPlace{1, 1});
        }
        std::filesystem::remove(path);
    }
    SECTION("as many hot roots as there can be, and a long eviction queue") {
        // The place is between the metadata document and these.
        for (int c = 0; c < 40; c++) {
            const SWMRPlace place{4, uint64_t(c) + 1};
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(NO);
                create(snp, MapT());
                change(snp, model, 900 + c, 400);
                REQUIRE(snp.set_place(place));
            }));
            REQUIRE(last(st) == place);
            REQUIRE(st->confirm(st->open()->snapshot_id()));
        }
        CHECK(check(st) == "");
        CHECK(head(st) == model);
    }
}

TEST_CASE("oltp confirmed: a store with block counters gives no places", "[store][swmr][oltp][confirmed]")
{
    introspect::store::init_memoria();
    Raw image(4 * MB, 0);
    auto st = create_lite_raw_swmr_store(Span<uint8_t>(image.data(), image.size()));
    auto snp = store::internal::begin(*st);
    CHECK(has(error_of(snp->set_place({1, 1})), "OLTP store"));
    CHECK(snp->place() == SWMRPlace{});
    store::internal::commit(snp);
    CHECK(snp->place() == SWMRPlace{});
}

TEST_CASE("oltp confirmed: a copy is of the confirmed commit", "[store][swmr][oltp][confirmed]")
{
    const bool compaction = GENERATE(false, true);
    // A few blocks, and more than a header lists.
    const int keys = GENERATE(10, 9000);
    INFO("with compaction: " << compaction << ", keys " << keys);
    Disk disk(Raw(4 * MB, 0));
    auto st = create_store(disk);
    Entries model;
    commit(st, YES, model, 1, keys);
    REQUIRE(st->confirm(commit(st, NO, model, 2, keys)));
    const Entries at = model;
    commit(st, NO, model, 3, 500);
    st->flush_head();
    const auto path = std::filesystem::temp_directory_path() / ("confirmed-copy-" + std::to_string(::getpid()));
    std::filesystem::remove(path);
    st->copy_to(U8String(path.string()), compaction);
    {
        auto copy = open_oltp_store(U8String(path.string()), params());
        CHECK(head(copy) == at);
        CHECK(confirmed(copy) == at);
        CHECK(check(copy) == "");
        // The empty store, the data, and a commit for the other point.
        if (compaction) CHECK(copy->open()->sequence_id() == 3);
        // Whatever its owner says of its last point.
        REQUIRE(copy->go_back());
        CHECK(head(copy) == at);
        CHECK(copy->unconfirmed() == 0);
        CHECK(check(copy) == "");
        Entries more = at;
        for (int c = 0; c < 4; c++) REQUIRE(copy->confirm(commit(copy, YES, more, 50 + c, 500)));
        CHECK(head(copy) == more);
        CHECK(check(copy) == "");
    }
    std::filesystem::remove(path);
}

// Fails a write or a flush from the operation `at` on.
class FailingDevice final: public BlockDevice {
    DiskDevice device_;
    uint64_t& left_;
    bool& reads_;
    Expected<void> step(bool counts) {
        if (counts && left_ && --left_ == 0) return make_error(ErrorCode::IO, "a failure");
        return {};
    }
public:
    FailingDevice(Disk& disk, uint64_t& left, bool& reads): device_(disk), left_(left), reads_(reads) {}
    size_t alignment() const noexcept override { return DEVICE_ALIGNMENT; }
    uint64_t size() const noexcept override { return device_.size(); }
    std::string describe() const override { return "failing"; }
    Expected<void> read(uint64_t pos, std::span<uint8_t> out) override { LOGOS_TRY_VOID(step(reads_)); return device_.read(pos, out); }
    Expected<void> write(uint64_t pos, std::span<const uint8_t> in) override { LOGOS_TRY_VOID(step(!reads_)); return device_.write(pos, in); }
    Expected<void> barrier() override { LOGOS_TRY_VOID(step(!reads_)); return device_.barrier(); }
    Expected<void> grow(uint64_t size) override { return device_.grow(size); }
};

TEST_CASE("oltp confirmed: the disk fails while commits are taken back", "[store][swmr][oltp][confirmed]")
{
    Disk disk(Raw(4 * MB, 0));
    introspect::store::init_memoria();
    uint64_t left = 0;
    bool reads = false;
    // The smallest cache: the superblock to go back to is read.
    auto st = create_oltp_store(std::make_unique<FailingDevice>(disk, left, reads), params(64 * KB));
    begin_store(st);
    Entries model;
    REQUIRE(st->confirm(commit(st, YES, model, 1, 4000)));
    const Entries at = model;
    commit(st, NO, model, 2, 4000);
    commit(st, YES, model, 3, 4000);

    SECTION("a read: nothing has changed, and the next try does it") {
        (void)head(st);     // others are in the cache now
        reads = true;
        left = 1;
        const auto r = st->go_back();
        INFO(error_of(r));
        if (!r) {
            CHECK(left == 0);
            CHECK(st->unconfirmed() == 2);
            CHECK(head(st) == model);
            REQUIRE(*st->go_back());
        }
        left = 0;
        CHECK_FALSE(r);
        CHECK(head(st) == at);
        CHECK(check(st) == "");
    }
    SECTION("the write that drops the point: no writers until the store is opened again") {
        for (uint64_t n: {1, 2}) {
            left = n;
            const auto r = st->go_back();
            if (n == 1) {
                CHECK_FALSE(r);
                CHECK(left == 0);
                break;
            }
        }
        CHECK(head(st) == at);
        CHECK(has(error_in([&]{ commit(st, NO, model, 4); }), "open the store again"));
        CHECK(has(error_of(st->go_back()), "open the store again"));
        st->close();
        Disk after(kept(disk));
        auto again = open_store(after);
        if (*again->go_back()) {}
        CHECK(head(again) == at);
        CHECK(check(again) == "");
    }
}

namespace {

// Calls `before` ahead of each operation, and `after` behind it.
class HookedDevice final: public BlockDevice {
public:
    struct Hooks { std::function<void(bool read)> before, after; std::function<void()> barrier; };
private:
    DiskDevice device_;
    Hooks& hooks_;

    template <typename Fn>
    Expected<void> hooked(bool read, Fn&& fn)
    {
        if (hooks_.before) hooks_.before(read);
        auto r = fn();
        if (hooks_.after) hooks_.after(read);
        return r;
    }
public:
    HookedDevice(Disk& disk, Hooks& hooks): device_(disk), hooks_(hooks) {}
    size_t alignment() const noexcept override { return DEVICE_ALIGNMENT; }
    uint64_t size() const noexcept override { return device_.size(); }
    std::string describe() const override { return "hooked"; }
    Expected<void> read(uint64_t pos, std::span<uint8_t> out) override { return hooked(true, [&]{ return device_.read(pos, out); }); }
    Expected<void> write(uint64_t pos, std::span<const uint8_t> in) override { return hooked(false, [&]{ return device_.write(pos, in); }); }
    Expected<void> barrier() override { if (hooks_.barrier) hooks_.barrier(); return hooked(false, [&]{ return device_.barrier(); }); }
    Expected<void> grow(uint64_t size) override { return device_.grow(size); }
};

// Where the superblock of a point is, by its header slot.
uint64_t superblock_of(const Raw& raw, const SnapshotID& id)
{
    for (size_t slot: {0, 4096}) {
        const auto* sb = ptr_cast<const Superblock>(raw.data() + slot);
        if (sb->snapshot_id() == id) return sb->superblock_file_pos();
    }
    FAIL("no such point");
    return 0;
}

}

TEST_CASE("oltp confirmed: a confirmation comes while commits are taken back", "[store][swmr][oltp][confirmed]")
{
    Disk disk(Raw(4 * MB, 0));
    Entries model;
    {
        auto st = create_store(disk);
        REQUIRE(st->confirm(commit(st, YES, model, 1, 2000)));
        commit(st, YES, model, 2, 2000);
        st->close();
    }
    HookedDevice::Hooks hooks;
    auto st = open_oltp_store(std::make_unique<HookedDevice>(disk, hooks), params(64 * KB));
    st->set_cp_timeout(-1);
    const auto id = commit(st, NO, model, 3, 4000);
    const Entries at = model;
    commit(st, NO, model, 4, 4000);
    CHECK(head(st) == model);
    // The superblock of the commit to go back to is read, and by then it is
    // another one.
    int came = 0;
    hooks.before = [&](bool read) {
        if (read && !came++) REQUIRE(st->confirm(id));
    };
    REQUIRE(*st->go_back());
    hooks.before = {};
    CHECK(came);
    CHECK(head(st) == at);
    CHECK(confirmed(st) == at);
    CHECK(st->unconfirmed() == 0);
    CHECK(check(st) == "");
}

// A point of the head and a return, each while the other one is at the disk.
TEST_CASE("oltp confirmed: flush_head() and a return wait for each other", "[store][swmr][oltp][confirmed]")
{
    const bool back_first = GENERATE(false, true);
    INFO("the return is first: " << back_first);
    Disk disk(Raw(4 * MB, 0));
    introspect::store::init_memoria();
    HookedDevice::Hooks hooks;
    auto st = create_oltp_store(std::make_unique<HookedDevice>(disk, hooks), params());
    begin_store(st);
    Entries model;
    REQUIRE(st->confirm(commit(st, YES, model, 1, 500)));
    REQUIRE(st->confirm(commit(st, NO, model, 2, 500)));
    const Entries at = model;
    commit(st, NO, model, 3, 500);
    // The return drops a point, so it writes.
    if (back_first) st->flush_head();
    commit(st, NO, model, 4, 500);

    bool at_disk = false;
    hooks.before = hooks.after = [&](bool) {
        at_disk = true;
        for (int c = 0; c < 20; c++) fibers::this_fiber::yield();
    };
    std::string errors;
    auto flush = [&] { try { st->flush_head(); } catch (const std::exception& e) { errors += e.what(); } };
    auto back  = [&] { if (auto r = st->go_back(); !r) errors += error_of(r); };
    fibers::fiber first([&] { back_first ? back() : flush(); });
    fibers::fiber second([&] {
        while (!at_disk) fibers::this_fiber::yield();
        back_first ? flush() : back();
    });
    REQUIRE(first.join());
    REQUIRE(second.join());
    hooks = {};
    CHECK(errors == "");
    CHECK(head(st) == at);
    CHECK(st->unconfirmed() == 0);
    CHECK(check(st) == "");
    // A flush_head() behind the return made it a point.
    CHECK(st->flush_head() == !back_first);
    Disk crashed(lost(disk));
    auto again = open_store(crashed);
    CHECK(head(again) == at);
    CHECK(check(again) == "");
}

TEST_CASE("oltp confirmed: the commit to go back to is damaged", "[store][swmr][oltp][confirmed]")
{
    Disk disk(Raw(4 * MB, 0));
    Entries model;
    SnapshotID last;
    uint64_t sure_pos = 0, last_pos = 0;
    Entries at;
    {
        auto st = create_store(disk);
        REQUIRE(st->confirm(commit(st, YES, model, 1, 2000)));
        const auto id = commit(st, YES, model, 2, 2000);
        REQUIRE(st->confirm(id));
        at = model;
        last = commit(st, YES, model, 3, 2000);
        sure_pos = superblock_of(disk.now, id);
        last_pos = superblock_of(disk.now, last);
        st->close();
    }
    auto damage = [&](Raw& raw, auto&& fn) {
        fn(*ptr_cast<Superblock>(raw.data() + sure_pos));
        Superblock::seal(std::span(raw).subspan(sure_pos, 4096));
    };
    auto unchanged = [&](const StoreP& st) {
        CHECK(st->unconfirmed() == 1);
        CHECK(head(st) == model);
        // Its owner may still confirm the last one.
        REQUIRE(st->confirm(last));
        Entries more = model;
        commit(st, YES, more, 4);
        CHECK(head(st) == more);
        CHECK(check(st) == "");
    };

    SECTION("its eviction queue") {
        Disk after(lost(disk));
        damage(after.now, [](Superblock& sb) {
            REQUIRE(sb.evc_queue_size() > 0);
            sb.evc_tail() = {};
        });
        auto st = open_store(after);
        const auto r = st->go_back();
        CHECK(has(error_of(r), "The eviction queue of snapshot"));
        unchanged(st);
    }
    SECTION("another snapshot's superblock is there, while the store runs") {
        Disk after(lost(disk));
        auto st = open_store(after, params(64 * KB));
        const Raw kept(after.now.begin() + long(sure_pos), after.now.begin() + long(sure_pos + 4096));
        std::memcpy(after.now.data() + sure_pos, after.now.data() + last_pos, 4096);
        CHECK(head(st) == model);       // it is not in the cache now
        const auto r = st->go_back();
        CHECK(has(error_of(r), "has the superblock of snapshot"));
        std::ranges::copy(kept, after.now.begin() + long(sure_pos));
        unchanged(st);
    }
    SECTION("or was before the open: what is confirmed is not known then") {
        Raw raw = lost(disk);
        std::memcpy(raw.data() + sure_pos, raw.data() + last_pos, 4096);
        Disk after(raw);
        CHECK(has(error_in([&]{ open_store(after); }), "whether the last one was confirmed is not known"));
        // Who knows it can open the store without the mode, or look at it.
        CHECK(head(open_store(after, params().inspect())) == model);
        CHECK(head(open_store(after, SWMRParams())) == model);
    }
}

TEST_CASE("oltp confirmed: a refused point lets others make theirs", "[store][swmr][oltp][confirmed]")
{
    Disk disk(Raw(4 * MB, 0));
    auto st = create_store(disk);
    Entries model;
    const auto first = commit(st, YES, model, 1);
    commit(st, NO, model, 2);
    const Entries before = model;
    auto w = writer::begin(*st);
    change(w, model, 3, 5);
    CHECK(has(error_in([&]{ writer::prepare(w, YES); }), "not confirmed"));
    REQUIRE(st->confirm(first));
    // In a fiber of its own: it must not wait for the writer.
    bool made = false;
    fibers::fiber other([&] { made = st->flush_head(); });
    for (int c = 0; c < 100 && !made; c++) fibers::this_fiber::yield();
    CHECK(made);
    CHECK([&]{ Disk crashed(lost(disk)); return head(open_store(crashed)); }() == before);
    writer::commit(w, NO);
    REQUIRE(other.join());
    CHECK(head(st) == model);
    CHECK(check(st) == "");
}

// CP3 and CP2, with readers of other threads.
TEST_CASE("oltp confirmed: read contexts see confirmed points only", "[store][swmr][oltp][confirmed][shown]")
{
    // Or, where commits are shown apart, what was shown (SC1, SC2 of
    // docs/shown-commits-design.md).
    const bool shows = GENERATE(false, true);
    INFO("shown apart: " << shows);
    introspect::store::init_memoria();
    const auto dir = std::filesystem::temp_directory_path() / ("confirmed-contexts-" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    constexpr int64_t KEYS = 3000;
    constexpr int VERSIONS = 4000;
    // A bounded file: the blocks that are taken back are used again at once.
    auto st = create_oltp_store(U8String((dir / "store").string()), SWMRParams(4).cache_size(MB).confirmed_apart().shown_apart(shows).max_file_size(16));
    begin_store(st);

    auto write = [&](int64_t version, ConsistencyPoint cp) {
        SnapshotID id;
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(cp);
            auto map = find<MapT>(snp, map_id());
            for (int64_t k = 0; k < KEYS; k++) map->upsert_key(k, k * 100000 + version);
            id = snp.snapshot_id();
        }));
        return id;
    };
    std::vector<std::atomic<bool>> allowed(VERSIONS);
    allowed[1] = true;
    REQUIRE(st->confirm(write(1, YES)));
    if (shows) REQUIRE(st->show());
    // A hub that is made while the last point waits begins at the one before.
    auto pending = write(2, YES);
    auto hub = st->reader_hub();
    CHECK(hub->published_sequence() == uint64_t(value_or_throw(st->open_confirmed())->sequence_id()));

    std::atomic<bool> stop{false};
    std::atomic<int> reads{0}, points{0};
    std::vector<std::string> errors(3);
    std::vector<std::thread> threads;
    for (size_t t = 0; t < errors.size(); t++) {
        threads.emplace_back([&, t] {
            try {
                int64_t seen = 0;
                std::optional<std::pair<SnapshotP, int64_t>> held;
                auto ctx = open_oltp_read_context(hub, SWMRParams().cache_size(256 * KB));
                auto version_of = [&](const SnapshotP& snp) {
                    int64_t version = -1, n = 0;
                    find<MapT>(snp, map_id())->for_each([&](auto key, auto value) {
                        const int64_t v = value - key * 100000;
                        if (version < 0) version = v;
                        if (v != version) throw std::runtime_error("a snapshot of two commits");
                        n++;
                    });
                    if (n != KEYS) throw std::runtime_error("entries missing");
                    return version;
                };
                for (int round = 0; !stop || round < 3; round++) {
                    auto snp = ctx->open();
                    const auto v = version_of(snp);
                    if (!allowed.at(size_t(v))) throw std::runtime_error("version " + std::to_string(v) + " is not confirmed");
                    if (v < seen) throw std::runtime_error("an older version than before");
                    if (v > seen) points++;
                    seen = v;
                    if (held && version_of(held->first) != held->second) throw std::runtime_error("a held snapshot changed");
                    if (round % 5 == 0) held.emplace(snp, v);
                    reads++;
                }
            }
            catch (const std::exception& e) {
                errors[t] = e.what();
            }
        });
    }
    int version = 2;
    std::mt19937 rng(7);
    allowed[2] = true;
    REQUIRE(st->confirm(pending));
    if (shows) REQUIRE(st->show());
    int backs = 0;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (std::chrono::steady_clock::now() < until && version + 10 < VERSIONS)
    {
        std::vector<std::pair<int, SnapshotID>> waiting;
        const int n = 1 + int(rng() % 4);
        for (int c = 0; c < n; c++) {
            version++;
            waiting.emplace_back(version, write(version, NO));
        }
        if (rng() % 2) {
            const size_t upto = rng() % waiting.size();
            const auto allow = [&] { for (size_t c = 0; c <= upto; c++) allowed[size_t(waiting[c].first)] = true; };
            if (shows) {
                // A point is rare, and shows nothing.
                if (rng() % 4 == 0) st->flush_head();
                REQUIRE(st->confirm(waiting[upto].second));
                if (rng() % 4) {
                    allow();
                    REQUIRE(st->show());
                }
            }
            else {
                allow();
                st->flush_head();
                REQUIRE(st->confirm(waiting[upto].second));
            }
        }
        else if (!shows || rng() % 4 == 0) st->flush_head();
        if (rng() % 3 == 0 || st->unconfirmed()) {
            backs += *st->go_back() ? 1 : 0;
        }
    }
    stop = true;
    for (auto& t: threads) t.join();
    for (const auto& e: errors) CHECK(e == "");
    INFO("versions " << version << ", backs " << backs << ", reads " << reads << ", points seen " << points);
    CHECK(backs > 10);
    CHECK(points > 10);
    CHECK(check(st) == "");
    st->close();
    st.reset();
    std::filesystem::remove_all(dir);
}

namespace {

// Commits, points, confirmations and returns at random, until the power goes.
struct Schedule {
    struct Commit {
        int number{};
        SnapshotID id;
        Entries entries;
    };
    static constexpr int EMPTY = -2;    // the commit before number 0

    uint64_t seed;
    uint64_t cache;
    Disk& disk;
    bool shows{};
    std::mt19937_64 rng{seed};
    StoreP st{};
    int next{1};
    std::vector<Commit> commits{};      // of the history, oldest first
    size_t confirmed{};                 // an index of commits
    // The commits of the store's points, and of the one that is being made
    // or taken back.
    std::vector<int> points{};
    int making{-1};
    int before{-1};                     // the point a return goes to
    std::map<int, Entries> all{};
    std::set<int> were_confirmed{};
    std::vector<std::pair<SnapshotP, Entries>> readers{};
    int backs{}, dropped_points{}, reopened{};

    uint64_t pick(uint64_t n) { return rng() % n; }
    Commit& head_commit() { return commits.back(); }

    void point_made(int number) { points.push_back(number); making = -1; }
    bool point_is_confirmed() const { return were_confirmed.contains(points.back()); }

    void write(bool point)
    {
        Commit c{next++, {}, head_commit().entries};
        if (point) making = c.number;
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(point ? YES : NO);
            change(snp, c.entries, c.number, pick(20) == 0 ? 2000 : int(1 + pick(40)));
            c.id = snp.snapshot_id();
            all[c.number] = c.entries;
        }));
        commits.push_back(std::move(c));
        if (point) point_made(commits.back().number);
    }

    void confirm(size_t upto)
    {
        for (size_t c = confirmed; c <= upto; c++) were_confirmed.insert(commits[c].number);
        value_or_throw(st->confirm(commits[upto].id));
        confirmed = upto;
    }

    void back()
    {
        const int to = commits[confirmed].number;
        const bool drops = points.back() > to;
        if (drops) before = points.at(points.size() - 2);
        const bool any = value_or_throw(st->go_back());
        if (any != (confirmed + 1 < commits.size())) FAIL("go_back() said " << any);
        commits.resize(confirmed + 1);
        if (drops) { points.pop_back(); dropped_points++; }
        before = -1;
        backs += any;
    }

    void verify(const char* what)
    {
        INFO("seed " << seed << ", commit " << next << ", " << what);
        if (head(st) != head_commit().entries) FAIL("the head");
        if (::confirmed(st) != commits[confirmed].entries) FAIL("the confirmed commit");
        if (st->unconfirmed() != commits.size() - 1 - confirmed) FAIL("the count");
        for (const auto& [snp, entries]: readers) if (read(snp) != entries) FAIL("a reader");
        if (const auto e = check(st); !e.empty()) FAIL(e);
    }

    void start()
    {
        st = create_store(disk, params(cache).shown_apart(shows));
        // The point before the last has the map too: a crash may go there.
        Commit first{0, {}, {}};
        first.id = commit(st, YES, first.entries, 1, 1);
        value_or_throw(st->confirm(first.id));
        all[EMPTY] = {};
        were_confirmed.insert(EMPTY);
        points.push_back(EMPTY);
        all[0] = first.entries;
        commits.push_back(std::move(first));
        were_confirmed.insert(0);
        points.push_back(0);
    }

    void run(int steps, bool verifies)
    {
        for (int s = 0; s < steps; s++)
        {
            const auto r = pick(100);
            const char* what = "";
            if (shows && pick(4) == 0) {
                const uint64_t flushes = disk.barriers;
                if (read(value_or_throw(st->show())) != commits[confirmed].entries) FAIL("what is shown is not the confirmed commit");
                if (disk.barriers != flushes) FAIL("a commit that is shown was flushed");
            }
            if (r < 45) { what = "a commit"; write(point_is_confirmed() && pick(3) == 0); }
            else if (r < 58) {
                what = "a point of the head";
                if (points.back() == head_commit().number) { if (st->flush_head()) FAIL("a point twice"); }
                else if (point_is_confirmed()) {
                    making = head_commit().number;
                    st->flush_head();
                    point_made(making);
                }
                else if (!has(error_in([&]{ st->flush_head(); }), "not confirmed")) FAIL("a second point that is not confirmed");
            }
            else if (r < 82) { what = "a confirmation"; confirm(confirmed + pick(commits.size() - confirmed)); }
            else if (r < 91) { what = "a return"; back(); }
            else if (r < 96) {
                what = "a reader";
                if (readers.size() > 2) readers.erase(readers.begin() + long(pick(readers.size())));
                else readers.emplace_back(value_or_throw(st->open_confirmed()), commits[confirmed].entries);
            }
            else {
                what = "a close and an open";
                readers.clear();
                // A close makes a point of its own, of the head.
                const bool makes = point_is_confirmed();
                if (makes) making = head_commit().number;
                st->close();
                st.reset();
                if (makes && points.back() != making) points.push_back(making);
                making = -1;
                st = open_store(disk, params(cache).shown_apart(shows));
                st->set_cp_timeout(-1);
                reopened++;
                // The history begins at the point before the last. Where the
                // close made a snapshot of its own, its point is of the same
                // commit as the one before: they are told apart by nothing.
                std::vector<Commit> now;
                const Entries was = ::confirmed(st);
                if (st->unconfirmed()) {
                    now.push_back({points.size() > 1 ? points[points.size() - 2] : points.back(),
                                   value_or_throw(st->open_confirmed())->snapshot_id(), was});
                    if (makes && was == all[points.back()]) now.back().number = points.back();
                }
                now.push_back({points.back(), st->open()->snapshot_id(), head(st)});
                commits = std::move(now);
                confirmed = 0;
                if (!were_confirmed.contains(commits[0].number)) FAIL("the open took a point that is not confirmed for one");
                // Its owner knows better, sometimes.
                if (were_confirmed.contains(points.back())) confirm(commits.size() - 1);
            }
            if (verifies) verify(what);
        }
    }
};

}

TEST_CASE("oltp confirmed: a random schedule", "[store][swmr][oltp][confirmed]")
{
    const uint64_t seed = GENERATE(range(1, 25));
    Disk disk(Raw(4 * MB, 0));
    Schedule s{seed, seed % 2 ? 64 * MB : 256 * KB, disk, seed % 4 > 1};
    s.start();
    s.run(120, true);
    CHECK(s.backs > 0);
}

// CP1: the power goes at any write.
TEST_CASE("oltp confirmed: a crash at any write", "[store][swmr][oltp][confirmed]")
{
    const uint64_t seed = GENERATE(range(100, 112));
    const uint64_t cache = seed % 2 ? 64 * MB : 256 * KB;
    uint64_t operations = 0, began = 0;
    {
        Disk disk(Raw(4 * MB, 0));
        Schedule s{seed, cache, disk, seed % 4 > 1};
        s.start();
        began = disk.operations;
        s.run(60, false);
        operations = disk.operations;
    }
    std::mt19937_64 rng(seed);
    const uint64_t stride = std::max<uint64_t>(1, (operations - began) / 60);
    for (uint64_t at = began + 1 + rng() % stride; at <= operations; at += 1 + rng() % (2 * stride))
    {
        INFO("seed " << seed << ", the power goes at operation " << at << " of " << operations);
        Disk disk(Raw(4 * MB, 0));
        Schedule s{seed, cache, disk, seed % 4 > 1};
        s.start();
        disk.cut_at = at;
        try { s.run(60, false); } catch (const std::exception&) {}
        s.readers.clear();
        try { if (s.st) s.st->close(); } catch (const std::exception&) {}
        s.st.reset();
        REQUIRE(disk.cut);

        for (int left = 0; left < 3; left++)
        {
            std::vector<char> stays(disk.pending.size());
            for (auto& k: stays) k = left == 0 ? 0 : left == 1 ? 1 : char(rng() % 2);
            Disk after(disk.after(stays));
            auto st = open_store(after, params(cache));
            const Entries found = head(st), sure = confirmed(st);
            // The last point, or the one that was being made or taken back.
            const bool last = found == s.all[s.points.back()];
            const bool made = s.making >= 0 && found == s.all[s.making];
            const bool back = s.before >= 0 && found == s.all[s.before];
            CHECK((last || made || back));
            // A confirmed one, no older than the point before the last.
            const int oldest = s.points.at(s.points.size() - 2);
            const bool was = std::ranges::any_of(s.were_confirmed, [&](int n) { return n >= oldest && s.all[n] == sure; });
            CHECK(was);
            CHECK(check(st) == "");
            REQUIRE(st->go_back());
            CHECK(head(st) == sure);
            CHECK(check(st) == "");
            // It goes on, and the next crash finds what is there now.
            Entries model = sure;
            const auto id = commit(st, YES, model, 1000 + left, 50);
            CHECK(check(st) == "");
            REQUIRE(st->confirm(id));
            Disk again(lost(after));
            auto third = open_store(again, params(cache));
            CHECK(head(third) == model);
        }
    }
}

// BC20 (docs/msqld-concurrency-design.md, CC1), and of ordinary stores too:
// the head is made a point beside an open writer, whose blocks the same flush
// writes. The cache took them for clean, and what the writer did to them
// while it held them was lost when they were evicted.
TEST_CASE("oltp confirmed: flush_head() beside a writer, with a small cache", "[store][swmr][oltp][confirmed]")
{
    introspect::store::init_memoria();
    const int mode = GENERATE(0, 1, 2);
    const bool apart = mode > 0, shows = mode > 1;
    for (uint32_t seed = 1; seed <= 24; seed++)
    {
        INFO("seed " << seed << ", confirmed apart: " << apart << ", shown apart: " << shows);
        std::mt19937 rnd(seed);
        Disk disk(Raw(16 * MB, 0));
        HookedDevice::Hooks hooks;
        const auto p = params(64 * KB).confirmed_apart(apart).shown_apart(shows);
        auto st = create_oltp_store(std::make_unique<HookedDevice>(disk, hooks), p);
        begin_store(st, apart);
        Entries model;
        const auto first = commit(st, YES, model, 1, 3000);
        if (apart) REQUIRE(st->confirm(first));

        hooks.before = [&](bool) {
            for (int c = rnd() % 4; c; c--) fibers::this_fiber::yield();
        };
        bool done = false;
        int points = 0;
        std::string errors;
        auto guard = [&](auto fn) {
            return [&, fn] {
                try { fn(); }
                catch (const std::exception& e) { errors += e.what(); }
                done = true;
            };
        };
        fibers::fiber writer(guard([&] {
            for (int c = 0; c < 40 && !done; c++) {
                SnapshotID id;
                value_or_throw(st->write([&](auto& snp) {
                    snp.set_consistency_point(NO);
                    // Blocks are split and merged: the writer holds some
                    // while it waits for others.
                    auto map = find<MapT>(snp, map_id());
                    const int64_t base = rnd() % 100000;
                    const bool removes = rnd() % 4 == 0;
                    for (int64_t k = 0, n = rnd() % 8 ? 1 + rnd() % 60 : 700; k < n; k++) {
                        const int64_t key = rnd() % 2 ? base + k : (base + k * 7919) % 100000;
                        if (removes) { map->remove_key(key); model.erase(key); }
                        else { map->upsert_key(key, c); model[key] = c; }
                    }
                    id = snp.snapshot_id();
                }));
                if (apart) value_or_throw(st->confirm(id));
                fibers::this_fiber::yield();
            }
        }));
        fibers::fiber flusher(guard([&] {
            while (!done) {
                for (int c = rnd() % 30; c; c--) fibers::this_fiber::yield();
                try { points += st->flush_head(); }
                catch (const std::exception& e) { if (!has(e.what(), "not confirmed")) throw; }
                fibers::this_fiber::yield();
            }
        }));
        // It has the writer's blocks evicted.
        fibers::fiber reader(guard([&] {
            while (!done) {
                (void)head(st);
                fibers::this_fiber::yield();
            }
        }));
        // Two that show at once: what one of them shows is never taken back by the other.
        std::vector<fibers::fiber> showers;
        for (int c = 0; c < (shows ? 2 : 0); c++) {
            showers.emplace_back(guard([&] {
                uint64_t last = 0;
                while (!done) {
                    const auto snp = value_or_throw(st->show());
                    const uint64_t now = snp->sequence_id();
                    if (now < last) throw std::runtime_error("an older commit is shown");
                    last = now;
                    fibers::this_fiber::yield();
                }
            }));
        }
        REQUIRE(writer.join());
        REQUIRE(flusher.join());
        REQUIRE(reader.join());
        for (auto& f: showers) REQUIRE(f.join());
        hooks = {};
        REQUIRE(errors == "");
        CHECK(points > 3);
        // A commit's own flush leaves nothing dirty: it sealed what it holds.
        commit(st, apart ? NO : YES, model, 7, 50);
        if (!apart) CHECK(st->cache_stats()->dirty_bytes == 0);
        REQUIRE(check(st) == "");
        REQUIRE(head(st) == model);
        st->close();
        auto again = open_store(disk, p);
        REQUIRE(head(again) == model);
        REQUIRE(check(again) == "");
        again->close();
    }
}

TEST_CASE("oltp shown: what it is of", "[store][swmr][oltp][shown]")
{
    introspect::store::init_memoria();
    Disk disk(Raw(4 * MB, 0));
    {
        auto st = create_store(disk);
        CHECK(has(error_of(st->show()), "SWMRParams::shown_apart()"));
        st->close();
    }
    CHECK(has(error_in([&]{ open_store(disk, SWMRParams().shown_apart()); }), "it needs confirmed_apart()"));
    Disk other(Raw(4 * MB, 0));
    CHECK(has(error_in([&]{ create_oltp_store(std::make_unique<DiskDevice>(other), SWMRParams().shown_apart()); }), "it needs confirmed_apart()"));
    // Nothing of it is in the file.
    auto st = open_store(disk, params().shown_apart());
    REQUIRE(st->show());
    st->close();
    CHECK(has(error_of(st->show()), "clos"));
}

TEST_CASE("oltp shown: a commit is shown without a point, and a point shows nothing", "[store][swmr][oltp][shown]")
{
    introspect::store::init_memoria();
    const auto dir = std::filesystem::temp_directory_path() / ("shown-" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const U8String path((dir / "store").string());
    auto st = create_oltp_store(path, SWMRParams(4).confirmed_apart().shown_apart());
    begin_store(st);
    auto hub = st->reader_hub();
    auto ctx = open_oltp_read_context(hub, SWMRParams());
    const auto seen = [&] { return read(ctx->open()); };
    Entries model;
    REQUIRE(st->show());
    CHECK(seen() == Entries());

    const auto one = commit(st, YES, model, 1);
    const Entries first = model;
    REQUIRE(st->confirm(one));
    CHECK(seen() == Entries());         // a point, confirmed
    auto shown = st->show();
    REQUIRE(shown);
    CHECK((*shown)->snapshot_id() == one);
    CHECK(seen() == first);

    const auto two = commit(st, NO, model, 2);
    const Entries second = model;
    const auto three = commit(st, NO, model, 3);
    const Entries third = model;
    CHECK(value_or_throw(st->show())->snapshot_id() == one);       // the others are not confirmed
    CHECK(seen() == first);
    REQUIRE(st->confirm(two));
    CHECK(seen() == first);
    CHECK(value_or_throw(st->show())->snapshot_id() == two);
    const auto held = ctx->open();
    CHECK(read(held) == second);

    // What a crash leaves has none of it. The copy is of a file whose store goes on.
    const auto copy = dir / "copy";
    std::filesystem::copy_file(dir / "store", copy);
    {
        auto after = open_oltp_store(U8String(copy.string()), SWMRParams().confirmed_apart().shown_apart());
        CHECK(head(after) == first);
        CHECK(check(after) == "");
        // It begins with what is confirmed by the store's own points.
        auto c = open_oltp_read_context(after->reader_hub(), SWMRParams());
        CHECK(read(c->open()) == Entries());
        REQUIRE(after->confirm(after->open()->snapshot_id()));
        REQUIRE(after->show());
        CHECK(read(c->open()) == first);
        c.reset();
        after->close();
    }

    // A return does not touch what is shown.
    CHECK(value_or_throw(st->go_back()));
    CHECK(seen() == second);
    CHECK(has(error_of(st->confirm(three)), "taken back"));
    model = second;
    REQUIRE(st->confirm(commit(st, NO, model, 4)));
    CHECK(st->flush_head());
    CHECK(seen() == second);
    REQUIRE(st->show());
    CHECK(seen() == model);
    CHECK(read(held) == second);
    CHECK(third != model);
    CHECK(check(st) == "");
    ctx.reset();
    st->close();
    st.reset();
    std::filesystem::remove_all(dir);
}

// SC2: when the commit that is shown becomes a point its superblock is written over. Whoever reads it at that moment may get a part of each.
TEST_CASE("oltp shown: a superblock that is being written over", "[store][swmr][oltp][shown]")
{
    introspect::store::init_memoria();
    const auto dir = std::filesystem::temp_directory_path() / ("shown-torn-" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    auto st = create_oltp_store(U8String((dir / "store").string()), SWMRParams(4).confirmed_apart().shown_apart());
    begin_store(st);
    auto hub = st->reader_hub();
    auto ctx = open_oltp_read_context(hub, SWMRParams());
    Entries model;
    REQUIRE(st->confirm(commit(st, NO, model, 1)));
    REQUIRE(st->show());

    const auto at = std::streamoff(hub->head().superblock_pos);
    std::string whole(4096, '\0');
    std::fstream file(dir / "store", std::ios::in | std::ios::out | std::ios::binary);
    file.seekg(at);
    REQUIRE(file.read(whole.data(), 4096));
    const auto put = [&](const std::string& bytes) {
        file.seekp(at);
        file.write(bytes.data(), 4096);
        file.flush();
    };
    std::string torn = whole;
    for (size_t c = 0; c < 512; c++) torn[c] = char(torn[c] ^ 0x55);
    put(torn);
    std::thread writer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        put(whole);
    });
    std::string error;
    Entries found;
    try { found = read(ctx->open()); }
    catch (const std::exception& e) { error = e.what(); }
    writer.join();
    CHECK(error == "");
    CHECK(found == model);

    // It is damage if it stays so.
    REQUIRE(st->confirm(commit(st, NO, model, 2)));
    REQUIRE(st->show());
    file.seekp(std::streamoff(hub->head().superblock_pos));
    file.write(torn.data(), 4096);
    file.flush();
    CHECK(has(error_in([&]{ ctx->open(); }), "fails its check word"));
    ctx.reset();
    st->close();
    st.reset();
    std::filesystem::remove_all(dir);
}

// The one thing that waits for the disk's flush is the point.
TEST_CASE("oltp shown: a commit is shown while a point is flushed", "[store][swmr][oltp][shown]")
{
    introspect::store::init_memoria();
    Disk disk(Raw(4 * MB, 0));
    HookedDevice::Hooks hooks;
    auto st = create_oltp_store(std::make_unique<HookedDevice>(disk, hooks), params().shown_apart());
    begin_store(st);
    Entries model;
    const auto one = commit(st, NO, model, 1);
    const Entries first = model;
    const auto two = commit(st, NO, model, 2);
    REQUIRE(st->confirm(one));

    int inside = 0;
    hooks.barrier = [&] {
        if (inside++) return;
        bool done = false;
        std::string error;
        fibers::fiber other([&] {
            try {
                // A commit before the point's, and the point's own.
                if (read(value_or_throw(st->show())) != first) error = "not the first commit";
                value_or_throw(st->confirm(two));
                if (read(value_or_throw(st->show())) != model) error = "not the second commit";
            }
            catch (const std::exception& e) { error = e.what(); }
            done = true;
        });
        for (int c = 0; c < 100000 && !done; c++) fibers::this_fiber::yield();
        CHECK(done);
        CHECK(error == "");
        if (done) CHECK(other.join());
        else other.detach();
    };
    CHECK(st->flush_head());
    hooks = {};
    CHECK(inside > 0);
    CHECK(check(st) == "");
    CHECK(head(st) == model);
    CHECK_FALSE(st->flush_head());
    st->close();
}

// The commit is shown whole or not at all.
TEST_CASE("oltp shown: the disk fails while a commit is shown", "[store][swmr][oltp][shown]")
{
    Disk disk(Raw(4 * MB, 0));
    auto st = create_store(disk, params().shown_apart());
    Entries model;
    REQUIRE(st->confirm(commit(st, YES, model, 1)));
    const auto one = value_or_throw(st->show())->snapshot_id();
    REQUIRE(st->confirm(commit(st, NO, model, 2, 200)));
    disk.cut_at = disk.operations + 1;
    CHECK(has(error_of(st->show()), "the power is off"));
    REQUIRE(disk.cut);
    // Nothing is lost: the blocks are in the cache, and the next try writes them.
    disk.go_on();
    CHECK(value_or_throw(st->show())->snapshot_id() != one);
    CHECK(head(st) == model);
    CHECK(check(st) == "");
    CHECK(st->flush_head());
    st->close();
    auto again = open_store(disk);
    CHECK(head(again) == model);
}
