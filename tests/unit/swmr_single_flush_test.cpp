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

// Consistency points of one flush (docs/oltp-single-flush-design.md, step F2)
// over a disk that loses, at a power cut, any of the writes since its last
// flush. A workload is cut at each of its device operations; what may be left
// on the disk is opened, cut again, and opened again. The laws: SF1 (the last
// point whole, or the one before), SF2 (a point whose commit has returned
// stays), SF4 (what an open has shown stays), SF6 (a store at rest is never
// taken back).

#include <memoria/store/internal/writer.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/introspect/store/registry.hpp>
#include <memoria/profiles/impl/cow_lite_profile.hpp>
#include <memoria/store/device/block_device.hpp>
#include <memoria/store/swmr/common/superblock.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>

#include "power_cut_disk.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <vector>

#include <malloc.h>

using namespace memoria;
using namespace memoria::store;
using test::Disk;
using test::DiskDevice;
using test::Raw;

namespace {

using MapT       = Map<BigInt, BigInt>;
using CtrID      = ApiProfileCtrID<CoreApiProfile>;
using Entries    = std::map<int64_t, int64_t>;
using StoreP     = SharedPtr<IOLTPStore<CoreApiProfile>>;
using Superblock = SWMRSuperblock<CowLiteProfile>;
using Kind       = SWMRNewBlocks::Kind;

constexpr uint64_t MB = 1ull << 20;
constexpr uint64_t Slot = 4096;

// `n` 1: the container that fills the store, which only check() reads.
CtrID map_id(uint64_t n = 0) {
    UID256 id(0x0fb6000000000003ull, 0x0fb6000000000003ull, 0x0fb6000000000003ull, 0x0fb6000000000003ull + (n << 8));
    id.set_type(UID256::Type::TYPE1);
    return id;
}

// Fails the operation `at` from now, and only it.
class FailingDevice final: public BlockDevice {
    DiskDevice device_;
    uint64_t& at_;
    ErrorCode code_;
    const std::function<void()>* before_{};
    Expected<void> step() {
        if (at_ && --at_ == 0) {
            if (before_) (*before_)();
            return make_error(code_, "a failure");
        }
        return {};
    }
public:
    FailingDevice(Disk& disk, uint64_t& at, ErrorCode code = ErrorCode::IO, const std::function<void()>* before = nullptr):
        device_(disk), at_(at), code_(code), before_(before) {}
    size_t alignment() const noexcept override { return DEVICE_ALIGNMENT; }
    uint64_t size() const noexcept override { return device_.size(); }
    std::string describe() const override { return "failing"; }
    Expected<void> read(uint64_t pos, std::span<uint8_t> out) override { return device_.read(pos, out); }
    Expected<void> write(uint64_t pos, std::span<const uint8_t> in) override { LOGOS_TRY_VOID(step()); return device_.write(pos, in); }
    Expected<void> barrier() override { LOGOS_TRY_VOID(step()); return device_.barrier(); }
    Expected<void> grow(uint64_t size) override { return device_.grow(size); }
};

struct Setup {
    uint64_t cache{64 * MB};
    uint64_t max_mb{0};
    int large{20000};       // keys of a commit with more blocks than a header lists

    SWMRParams params(bool one_flush = true) const {
        return SWMRParams().cache_size(cache).max_file_size(max_mb).single_flush(one_flush);
    }
};

StoreP open_store(Disk& disk, const SWMRParams& params) {
    return open_oltp_store(std::make_unique<DiskDevice>(disk), params);
}

StoreP create_store(Disk& disk, const SWMRParams& params)
{
    introspect::store::init_memoria();
    auto st = create_oltp_store(std::make_unique<DiskDevice>(disk), params);
    value_or_throw(st->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        create(snp, MapT(), map_id());
    }));
    return st;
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

template <typename Snp>
void change(Snp& snp, Entries& model, int seed, int keys)
{
    auto map = find<MapT>(snp, map_id());
    for (int64_t k = 0; k < keys; k++) {
        const int64_t key = (k * 7919 + seed * 104729) % 60000;
        map->upsert_key(key, key + seed);
        model[key] = key + seed;
    }
}

void commit(const StoreP& st, ConsistencyPoint cp, Entries& model, int seed, int keys)
{
    value_or_throw(st->write([&](auto& snp) {
        snp.set_consistency_point(cp);
        change(snp, model, seed, keys);
    }));
}

const Superblock* slot(const Raw& bytes, int n) {
    return ptr_cast<const Superblock>(bytes.data() + n * Slot);
}

// The last point's header.
const Superblock* header(const Raw& bytes) {
    return slot(bytes, slot(bytes, 0)->consistency_point_sequence_id() > slot(bytes, 1)->consistency_point_sequence_id() ? 0 : 1);
}

// The one flush may be forced on or off for a whole run.
bool one_flush_is_forced_off() {
    const char* env = std::getenv("MEMORIA_SWMR_SINGLE_FLUSH");
    return env && env[0] == '0';
}

// What a store may be found with after a cut at any moment: the last point
// whose call has returned, and the one being made.
struct Work {
    int large{Setup{}.large};
    std::vector<Entries> allowed{};

    void making(const Entries& next) { allowed.push_back(next); }
    void made(const Entries& last) { allowed.assign(1, last); }

    // `barriers`: how many each step took.
    void run(const StoreP& st, Entries model, Disk& disk, std::map<std::string, uint64_t>* barriers = nullptr)
    {
        namespace internal = ::memoria::store::internal;
        uint64_t before = disk.barriers;
        auto count = [&](const char* what) {
            if (barriers) (*barriers)[what] = disk.barriers - before;
            before = disk.barriers;
        };
        auto point = [&](const char* what, ConsistencyPoint cp, int seed, int keys, int fill = 0) {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(cp);
                change(snp, model, seed, keys);
                auto map = find<MapT>(snp, map_id(1));
                for (int64_t k = 0; k < fill; k++) map->upsert_key(k * 7919 % 60000, seed);
                making(model);
            }));
            made(model);
            count(what);
        };

        made(model);
        point("a point", ConsistencyPoint::YES, 11, 3);
        commit(st, ConsistencyPoint::NO, model, 12, 3);
        commit(st, ConsistencyPoint::NO, model, 13, 2);
        count("no point");
        point("after two commits", ConsistencyPoint::YES, 14, 3);
        {
            // Prepared and rolled back.
            Entries never = model;
            auto snp = internal::begin(*st);
            change(snp, never, 15, 3);
            making(never);
            internal::prepare(snp, ConsistencyPoint::YES);
            made(never);
            count("a prepare");
            making(model);
            internal::rollback(snp);
            made(model);
            count("its rollback");
        }
        point("after a rollback", ConsistencyPoint::YES, 16, 2);
        {
            // The head made a point under an open writer.
            commit(st, ConsistencyPoint::NO, model, 17, 3);
            auto snp = internal::begin(*st);
            Entries next = model;
            change(snp, next, 18, 2);
            making(model);
            before = disk.barriers;
            st->flush_head();
            made(model);
            count("flush_head");
            change(snp, next, 19, 2);
            making(next);
            internal::commit(snp, ConsistencyPoint::YES);
            made(next);
            model = next;
            count("the writer's");
        }
        point("a full point", ConsistencyPoint::FULL, 20, 2);
        // More blocks than the header lists; the store grows.
        point("a large point", ConsistencyPoint::YES, 21, 3, large);
        point("after the large one", ConsistencyPoint::YES, 22, 2);
        point("and another", ConsistencyPoint::YES, 23, 2);
        commit(st, ConsistencyPoint::NO, model, 24, 3);
        making(model);
        st->close();
        made(model);
        count("close");
    }
};

// The store's file before the work, and what is in it. A container that the
// work does not touch fills it, so that it has to grow in the work.
Raw base_image(Entries& model)
{
    Disk disk(Raw(2 * MB, 0));
    auto st = create_store(disk, Setup{}.params());
    commit(st, ConsistencyPoint::YES, model, 1, 1500);
    commit(st, ConsistencyPoint::YES, model, 2, 3);
    commit(st, ConsistencyPoint::YES, model, 3, 3);
    value_or_throw(st->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        create(snp, MapT(), map_id(1));
    }));
    Raw image;
    for (int64_t c = 0; disk.now.size() == 2 * MB; c++) {
        REQUIRE(disk.pending.empty());
        image = disk.durable;
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = find<MapT>(snp, map_id(1));
            for (int64_t k = 0; k < 400; k++) map->upsert_key(c * 400 + k, k);
        }));
    }
    st->close();
    return image;
}

// Some of the subsets of `n` writes: all of them when there are few, else
// none, all, each one alone, each one missing, and some at random.
std::vector<std::vector<char>> subsets(size_t n, std::mt19937& rnd)
{
    std::vector<std::vector<char>> out;
    if (n <= 3) {
        for (size_t bits = 0; bits < (size_t{1} << n); bits++) {
            std::vector<char> kept(n);
            for (size_t c = 0; c < n; c++) kept[c] = (bits >> c) & 1;
            out.push_back(std::move(kept));
        }
        return out;
    }
    out.emplace_back(n, 0);
    out.emplace_back(n, 1);
    for (size_t c = 0; c < std::min<size_t>(n, 8); c++) {
        const size_t at = n <= 8 ? c : rnd() % n;
        out.emplace_back(n, 0);
        out.back()[at] = 1;
        out.emplace_back(n, 1);
        out.back()[at] = 0;
    }
    for (int c = 0; c < 4; c++) {
        std::vector<char> kept(n);
        for (auto& k: kept) k = rnd() & 1;
        out.push_back(std::move(kept));
    }
    return out;
}

bool is_one_of(const Entries& found, const std::vector<Entries>& allowed) {
    return std::ranges::find(allowed, found) != allowed.end();
}

void cut_everywhere(const Setup& setup)
{
    // Thousands of images of a few MB: from the heap, not each from the
    // system (three times as fast).
    ::mallopt(M_MMAP_THRESHOLD, 64 << 20);
    ::mallopt(M_TRIM_THRESHOLD, 1 << 30);

    Entries model;
    const Raw image = base_image(model);
    uint64_t total;
    std::vector<char> cuts;
    {
        Disk disk(image);
        Work work{.large = setup.large};
        work.run(open_store(disk, setup.params()), model, disk);
        total = disk.operations;
        // Every operation near a flush, and a part of a long row of writes.
        cuts.resize(total + 1);
        for (uint64_t k = 1; k <= total; k++) cuts[k] = k % std::max<uint64_t>(41, total / 40) == 0;
        for (uint64_t at: disk.flushed_at) {
            for (uint64_t k = at > 16 ? at - 16 : 1; k <= std::min(at + 4, total); k++) cuts[k] = 1;
        }
        // The store has grown.
        CHECK(disk.durable.size() > image.size());
    }

    std::mt19937 rnd(3);
    size_t opened = 0, went_back = 0;
    for (uint64_t k = 1; k <= total; k++)
    {
        if (!cuts[k]) continue;
        Disk disk(image);
        disk.cut_at = k;
        Work work{.large = setup.large};
        {
            StoreP st;
            try {
                st = open_store(disk, setup.params());
                work.run(st, model, disk);
            }
            catch (const std::exception&) {}
            st.reset();
        }
        REQUIRE(disk.cut);
        if (work.allowed.empty()) work.made(model);

        const auto cases = subsets(disk.pending.size(), rnd);
        for (size_t c = 0; c < cases.size(); c++)
        {
            INFO("cut at " << k << " of " << total << ", " << disk.pending.size() << " writes at risk, case " << c);
            const Raw left = disk.after(cases[c]);
            Disk again(left);
            auto st = open_store(again, setup.params());
            const Entries found = read(st);
            REQUIRE(is_one_of(found, work.allowed));        // SF1, SF2
            opened++;
            went_back += !st->dropped_point().is_empty();
            if (c % 4 == 0) CHECK(check(st) == "");
            if (c % 8 == 0) {
                // It goes on from there.
                Entries more = found;
                commit(st, ConsistencyPoint::YES, more, 30, 4);
                commit(st, ConsistencyPoint::NO, more, 31, 4);
                commit(st, ConsistencyPoint::YES, more, 32, 4);
                CHECK(check(st) == "");
                st->close();
                st = open_store(again, setup.params());
                CHECK(st->dropped_point().is_empty());
                CHECK(read(st) == more);
            }
            st->close();
        }

        // The process died, the disk did not: the writes are in its cache.
        // An open shows a state, then the power goes. The state stays.
        for (uint64_t second = 0; second < 4; second++)
        {
            INFO("cut at " << k << " of " << total << ", the process only; the open cut at " << second);
            Disk alive = disk;
            alive.go_on();
            alive.operations = 0;
            alive.cut_at = second;
            Entries found;
            bool shown = false;
            {
                StoreP st;
                try {
                    st = open_store(alive, setup.params());
                    found = read(st);
                    shown = true;
                    REQUIRE(is_one_of(found, work.allowed));
                }
                catch (const std::exception&) {}
                alive.cut = true;       // no close
                st.reset();
            }
            if (second == 0) REQUIRE(shown);
            for (const auto& kept: subsets(alive.pending.size(), rnd)) {
                Disk last(alive.after(kept));
                auto st = open_store(last, setup.params());
                const Entries now = read(st);
                if (shown) {
                    REQUIRE(now == found);                  // SF4
                }
                else {
                    REQUIRE(is_one_of(now, work.allowed));
                }
                st->close();
            }
        }
    }
    // The cuts did what the mode is about.
    CHECK(opened > 500);
    if (!one_flush_is_forced_off()) CHECK(went_back > 100);
}

}

TEST_CASE("single flush: how many flushes there are", "[store][swmr][oltp][single-flush]")
{
    Entries model;
    const Raw image = base_image(model);
    for (bool one: {true, false})
    {
        if (std::getenv("MEMORIA_SWMR_SINGLE_FLUSH")) break;
        INFO("one flush: " << one);
        Disk disk(image);
        std::map<std::string, uint64_t> n;
        Work work;
        auto st = open_store(disk, Setup{}.params(one));
        work.run(st, model, disk, &n);
        const uint64_t small = one ? 1 : 2;
        CHECK(n["a point"] == small);
        CHECK(n["no point"] == 0);
        CHECK(n["after two commits"] == small);
        CHECK(n["a prepare"] == small);
        CHECK(n["its rollback"] == 1);
        CHECK(n["after a rollback"] == small);
        CHECK(n["flush_head"] == small);
        CHECK(n["the writer's"] == small);
        CHECK(n["a full point"] == 2);
        CHECK(n["a large point"] == 2);
        CHECK(n["after the large one"] == small);
        CHECK(n["close"] == 2);
        CHECK(!header(disk.durable)->is_unflushed());
    }
}

TEST_CASE("single flush: a cut at every operation", "[store][swmr][oltp][single-flush]")
{
    cut_everywhere(Setup{});
}

// Blocks are written before their commit, and the cache keeps none.
TEST_CASE("single flush: any cut with no cache", "[store][swmr][oltp][single-flush]")
{
    cut_everywhere(Setup{.cache = 0, .large = 2500});
}

// SF6: a clean close leaves a point that was flushed before its header.
TEST_CASE("single flush: a store at rest is never taken back", "[store][swmr][oltp][single-flush]")
{
    Entries model;
    Disk disk(base_image(model));
    if (!one_flush_is_forced_off()) REQUIRE(header(disk.durable)->is_unflushed());
    // Opened and closed with nothing done: the last commit was a point.
    open_store(disk, Setup{}.params())->close();
    CHECK(disk.pending.empty());
    REQUIRE_FALSE(header(disk.durable)->is_unflushed());

    // Once more: nothing is left to do but the flush of an open.
    const uint64_t operations = disk.operations, barriers = disk.barriers;
    open_store(disk, Setup{}.params())->close();
    CHECK(disk.operations == operations + 1);
    CHECK(disk.barriers == barriers + 1);

    const auto* sb = header(disk.durable);
    REQUIRE(sb->new_blocks());
    for (const auto& entry: sb->new_blocks()->entries())
    {
        const auto alc = AllocationMetadata<CoreApiProfile>::from_raw(entry.block);
        INFO("a damaged block at " << alc.position() * Slot);
        Disk damaged(disk.durable);
        damaged.now[alc.position() * Slot + 300] ^= 0xFF;
        std::string error;
        try {
            auto st = open_store(damaged, SWMRParams().inspect());
            CHECK(st->dropped_point().is_empty());
            error = check(st);
            st->close();
        }
        catch (const std::exception& ex) {
            error = ex.what();
        }
        CHECK(error != "");
    }
}

// The point of a close needs room; without it the store closes at its last
// point, which is durable.
TEST_CASE("single flush: a store with no room left closes", "[store][swmr][oltp][single-flush]")
{
    Setup setup{.max_mb = 2};
    Disk disk(Raw(2 * MB, 0));
    auto st = create_store(disk, setup.params());
    Entries model;
    // By large commits, then by small ones into what these left.
    int keys = 200;
    bool full = false;
    for (int c = 0; c < 8000 && !full; c++) {
        Entries next = model;
        // New keys only: nothing is freed for the next ones.
        auto r = catch_as_error([&] {
            value_or_throw(st->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::YES);
                auto map = find<MapT>(snp, map_id());
                for (int64_t k = 0; k < keys; k++) {
                    map->upsert_key(c * 200 + k, c);
                    next[c * 200 + k] = c;
                }
            }));
        });
        if (r) {
            model = next;
        }
        else {
            REQUIRE(has_error_code(r.error(), ErrorCode::OUT_OF_SPACE));
            full = keys == 1;
            keys = 1;
        }
    }
    REQUIRE(full);
    CHECK_NOTHROW(st->close());
    st = open_store(disk, setup.params());
    CHECK(st->dropped_point().is_empty());
    CHECK(read(st) == model);
    CHECK(check(st) == "");
    st->close();
}

// The disk under the store's file is full: every commit is durable, and so the
// close is good.
TEST_CASE("single flush: a close that finds no room on the disk", "[store][swmr][oltp][single-flush]")
{
    Entries model;
    const Raw image = base_image(model);
    for (uint64_t k = 1; ; k++)
    {
        INFO("operation " << k << " of the close fails");
        Disk disk(image);
        uint64_t at = 0;
        auto st = open_oltp_store(std::make_unique<FailingDevice>(disk, at, ErrorCode::OUT_OF_SPACE), Setup{}.params());
        Entries now = model;
        commit(st, ConsistencyPoint::YES, now, 50, 3);
        at = k;
        CHECK_NOTHROW(st->close());
        const bool all = at > 0;
        st = open_store(disk, Setup{}.params());
        CHECK(read(st) == now);
        CHECK(check(st) == "");
        st->close();
        if (all) {
            CHECK((k > 3 || one_flush_is_forced_off()));
            break;
        }
    }
}

// The first sectors of a header alone: it has this build's version, and not its kind of store. That is a torn write, and no other build's store.
TEST_CASE("single flush: a header of which the first sector is there", "[store][swmr][oltp][single-flush]")
{
    Entries model;
    const Raw image = base_image(model);
    for (const size_t there: {512, 1024, 2048}) {
        INFO("bytes " << there);
        Raw bytes = image;
        for (int n = 0; n < 2; n++) std::memset(bytes.data() + n * Slot + there, 0, Slot - there);
        Disk disk(bytes);
        std::string error;
        try { open_store(disk, Setup{}.params()); }
        catch (const std::exception& ex) { error = ex.what(); }
        CHECK(error.find("torn write") != std::string::npos);
        CHECK(error.find("format version") == std::string::npos);
    }
    // One of them: the other is taken.
    Raw bytes = image;
    const int last = header(bytes) == slot(bytes, 0) ? 0 : 1;
    std::memset(bytes.data() + (1 - last) * Slot + 512, 0, Slot - 512);
    Disk disk(bytes);
    auto st = open_store(disk, Setup{}.params());
    CHECK(read(st) == model);
    st->close();
}

// flush_head() fails beside an open writer, whose point would be written over the last one that is whole. Then it takes any one lost write, and
// the store has no point at all.
TEST_CASE("single flush: a writer that was open when a point of the head failed", "[store][swmr][oltp][single-flush]")
{
    Entries model;
    const Raw image = base_image(model);
    std::mt19937 rnd(17);
    size_t failed = 0;
    // It begins before that point, or while it is made: then it has the number after it, and the other slot.
    for (const bool meanwhile: {false, true})
    for (const auto cp: {ConsistencyPoint::YES, ConsistencyPoint::NO})
    {
        for (uint64_t k = 1; ; k++)
        {
            INFO("operation " << k << " fails, " << (cp == ConsistencyPoint::YES ? "a point" : "no point") << (meanwhile ? ", begun meanwhile" : ""));
            REQUIRE(k < 100);
            // The power goes in the writer's commit, or after it.
            bool over = false;
            for (const uint64_t cut: {0, 1, 2, 3, 4, 5, 6}) {
            INFO("a cut at its operation " << cut);
            Disk disk(image);
            uint64_t at = 0;
            std::function<void()> begin;
            auto st = open_oltp_store(std::make_unique<FailingDevice>(disk, at, ErrorCode::IO, &begin), Setup{}.params());
            Entries head = model;
            commit(st, ConsistencyPoint::NO, head, 40, 3);
            Entries mine = head;
            decltype(memoria::store::internal::begin(*st)) snp;
            begin = [&] {
                if (!snp) snp = memoria::store::internal::begin(*st);
            };
            if (!meanwhile) begin();
            at = k;
            bool flushed = true, went = true;
            try { st->flush_head(); }
            catch (const std::exception&) { flushed = false; }
            over = at > 0;
            at = 0;
            begin();
            change(snp, mine, 41, 3);
            if (cut) disk.cut_at = disk.operations + cut;
            try { memoria::store::internal::commit(snp, cp); }
            catch (const std::exception& ex) {
                went = false;
                CHECK((disk.cut || std::string(ex.what()).find("takes no writers") != std::string::npos));
            }
            CHECK((went == flushed || disk.cut));
            if (!disk.cut) CHECK(read(st) == (went ? mine : head));
            failed += !flushed;
            disk.cut = true;
            snp.reset();
            st.reset();
            disk.cut = false;
            for (int n = 0; n < 40; n++) {
                std::vector<char> kept(disk.pending.size());
                for (char& c: kept) c = n == 0 ? 0 : n == 1 ? 1 : rnd() % 4 > 0;
                Disk later(disk.after(kept));
                auto again = open_store(later, Setup{}.params());
                const Entries found = read(again);
                if (flushed) CHECK((found == mine || (found == head && !(went && cp == ConsistencyPoint::YES))));
                else CHECK((found == model || found == head));
                CHECK(check(again) == "");
                again->close();
            }
            }
            if (over) break;
        }
    }
    CHECK(failed > 4);
}

// A write or the flush fails: the commit does, and what is opened later is
// the point before or this one.
TEST_CASE("single flush: a device that fails once", "[store][swmr][oltp][single-flush]")
{
    Entries model;
    const Raw image = base_image(model);
    size_t refused = 0;
    for (uint64_t k = 1; ; k++)
    {
        INFO("operation " << k << " fails");
        Disk disk(image);
        uint64_t at = 0;
        auto st = open_oltp_store(std::make_unique<FailingDevice>(disk, at), Setup{}.params());
        at = k;
        Entries next = model;
        std::string error;
        try {
            commit(st, ConsistencyPoint::YES, next, 40, 3);
        }
        catch (const std::exception& ex) {
            error = ex.what();
        }
        if (error.empty()) {
            CHECK(at > 0);
            CHECK(k > 4);
            break;
        }
        CHECK(read(st) == model);

        // Another commit goes, or the store takes no writers: a flush that
        // failed may have lost any write before it.
        Entries more = model;
        bool went = true;
        try {
            commit(st, ConsistencyPoint::YES, more, 41, 3);
        }
        catch (const std::exception& ex) {
            went = false;
            refused++;
            CHECK(std::string(ex.what()).find("takes no writers") != std::string::npos);
        }
        disk.cut = true;
        st.reset();
        disk.cut = false;

        Disk later(disk.durable);
        auto again = open_store(later, Setup{}.params());
        const Entries found = read(again);
        CHECK((went ? found == more : found == model || found == next));
        CHECK(check(again) == "");
        again->close();
    }
    CHECK(refused == 1);
}

namespace {

// Points of every kind, two-phase ones too, commits without one, readers, closes and cuts, in any order.
struct AnyOrder {
    using Reader = decltype(std::declval<StoreP>()->open());

    std::mt19937_64 rnd;
    Setup setup;
    Disk disk{Raw(2 * MB, 0)};
    uint64_t fails{};                   // the write or flush from now that fails
    StoreP st;
    Entries head;                       // the last commit
    std::vector<Entries> allowed;       // what may be found after a cut now
    uint64_t marks{};                   // of two-phase commits
    uint64_t in_doubt{};                // the one that was not decided, 0: none
    std::set<uint64_t> decided;
    std::vector<std::pair<Reader, Entries>> readers;
    size_t cuts{}, back{}, doubts{}, kept{}, failures{};

    explicit AnyOrder(uint64_t seed): rnd(seed)
    {
        setup.cache = std::array<uint64_t, 3>{64 * MB, 0, 1 * MB}[seed % 3];
        create_store(disk, params())->close();
        disk.pending.clear();
        disk.durable = disk.now;
        allowed = {head};
        open();
    }

    uint64_t up_to(uint64_t n) { return rnd() % (n + 1); }
    bool chance(int percent) { return int(rnd() % 100) < percent; }

    SWMRParams params()
    {
        SWMRParams p = setup.params(!chance(10));
        p.resolve_in_doubt([this](const UUID& asked) {
            doubts++;
            if (decided.contains(asked.lo())) return true;
            REQUIRE(asked.lo() == in_doubt);
            const bool yes = chance(50);
            allowed = {yes ? allowed.back() : allowed.front()};
            in_doubt = 0;
            if (yes) decided.insert(asked.lo());
            kept += yes;
            return yes;
        });
        return p;
    }
    void open()
    {
        fails = 0;
        st = open_oltp_store(std::make_unique<FailingDevice>(disk, fails), params());
        back += !st->dropped_point().is_empty();
        head = read(st);
        if (std::exchange(in_doubt, 0)) allowed = {allowed.front()};       // nobody asked: it was not prepared
        INFO("found " << head.size() << " entries, " << allowed.size() << " states are allowed");
        REQUIRE(is_one_of(head, allowed));
        allowed = {head};
        if (chance(25)) REQUIRE(check(st) == "");
    }

    template <typename Snp>
    void work(Snp& snp, Entries& model)
    {
        auto map = find<MapT>(snp, map_id());
        const int n = chance(5) ? 6000 : chance(20) ? 300 : 4;
        const bool removes = chance(30);
        const int64_t from = int64_t(up_to(20000));
        for (int64_t k = 0; k < n; k++) {
            const int64_t key = removes ? from + k : (from + k * 7919) % 30000;
            if (removes) {
                map->remove_key(key);
                model.erase(key);
            }
            else {
                const auto v = int64_t(up_to(1 << 20));
                map->upsert_key(key, v);
                model[key] = v;
            }
        }
    }
    // The head is durable from now on.
    void point(Entries now)
    {
        head = std::move(now);
        allowed = {head};
    }
    void flush_head()
    {
        allowed.push_back(head);
        st->flush_head();
        point(head);
    }

    void step()
    {
        namespace internal = ::memoria::store::internal;
        const auto what = up_to(99);
        if (what < 25) {
            Entries next = head;
            commit_of(ConsistencyPoint::NO, next);
            head = std::move(next);
        }
        else if (what < 55) {
            Entries next = head;
            commit_of(chance(15) ? ConsistencyPoint::FULL : ConsistencyPoint::YES, next);
            point(std::move(next));
        }
        else if (what < 65) {
            auto snp = internal::begin(*st);
            Entries next = head;
            work(snp, next);
            if (chance(40)) flush_head();
            if (chance(50)) work(snp, next);
            allowed.push_back(next);
            internal::prepare(snp, chance(15) ? ConsistencyPoint::FULL : ConsistencyPoint::YES);
            if (chance(50)) {
                allowed = {next};
                internal::commit(snp, ConsistencyPoint::YES);
                point(std::move(next));
            }
            else {
                internal::rollback(snp);
                allowed.pop_back();
            }
        }
        else if (what < 80) {
            flush_head();
            auto snp = internal::begin(*st);
            Entries next = head;
            work(snp, next);
            in_doubt = ++marks;
            allowed.push_back(next);
            internal::prepare_two_phase(snp, UUID(1, in_doubt));
            if (chance(60)) {
                decided.insert(std::exchange(in_doubt, 0));
                allowed = {next};
                internal::commit(snp, ConsistencyPoint::YES);
                point(std::move(next));
            }
            else if (chance(80)) {
                internal::rollback(snp);
                allowed.pop_back();
                in_doubt = 0;
            }
            else {
                die();
            }
        }
        else if (what < 88) {
            flush_head();
        }
        else if (what < 92) {
            readers.emplace_back(st->open(), head);
        }
        else if (what < 96) {
            if (!readers.empty()) {
                for (auto& [snp, had]: readers) {
                    Entries now;
                    find<MapT>(snp, map_id())->for_each([&](auto k, auto v) { now[k] = v; });
                    REQUIRE(now == had);
                }
                if (chance(50)) readers.clear();
            }
        }
        else if (what < 98) {
            readers.clear();
            allowed.push_back(head);
            st->close();
            point(head);
            open();
        }
        else {
            const Entries now = read(st);
            REQUIRE(now == head);
        }
    }
    void commit_of(ConsistencyPoint cp, Entries& next)
    {
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(cp);
            work(snp, next);
            if (cp != ConsistencyPoint::NO) allowed.push_back(next);
        }));
    }

    struct Dead {};
    // A writer that is let go would roll back, so nothing is written from here on.
    [[noreturn]] void die()
    {
        disk.cut = true;
        throw Dead();
    }

    // To the next cut, and what is found after it.
    void life()
    {
        if (chance(70)) disk.cut_at = disk.operations + 1 + up_to(chance(50) ? 60 : 400);
        if (chance(20)) fails = 1 + up_to(100);
        bool died = false;
        try {
            for (int n = 0; n < 60; n++) step();
        }
        catch (const Dead&) {
            died = true;
        }
        catch (const std::exception& e) {
            INFO(e.what());
            const std::string text = e.what();
            REQUIRE((disk.cut || text.contains("a failure") || text.contains("takes no writers")));
            failures += !disk.cut;
        }
        // The power goes, or the process alone.
        readers.clear();
        const bool power = (disk.cut && !died) || chance(70);
        disk.cut = true;                                // nothing more is written, whoever lives
        st.reset();
        if (power) {
            cuts++;
            std::vector<char> left(disk.pending.size());
            const int most = std::array{0, 30, 70, 95, 100}[up_to(4)];
            for (char& k: left) k = chance(most);
            Raw now = disk.after(left);
            disk = Disk(std::move(now));
        }
        else {
            disk.go_on();
        }
        disk.cut = false;
        disk.cut_at = 0;
        open();
    }
};

}

// Any order: SF1, SF2, SF4 where points of all kinds follow each other, also after an open that went back, and with decisions on a head in doubt.
TEST_CASE("single flush: points of every kind in any order", "[store][swmr][oltp][single-flush]")
{
    introspect::store::init_memoria();
    const char* const given = std::getenv("MEMORIA_TEST_SEED");
    const uint64_t first = given ? std::strtoull(given, nullptr, 10) : 1, count = given ? 1 : 20;
    size_t cuts = 0, back = 0, doubts = 0, kept = 0, failures = 0;
    for (uint64_t seed = first; seed < first + count; seed++) {
        INFO("seed " << seed);
        AnyOrder a(seed);
        for (int n = 0; n < 12; n++) {
            INFO("life " << n);
            a.life();
        }
        REQUIRE(check(a.st) == "");
        a.st->close();
        cuts += a.cuts;
        back += a.back;
        doubts += a.doubts;
        kept += a.kept;
        failures += a.failures;
    }
    if (given) return;
    CAPTURE(cuts, back, doubts, kept, failures);
    CHECK(cuts > 100);
    if (!one_flush_is_forced_off()) CHECK(back > 20);
    CHECK(doubts > 10);
    CHECK(kept > 5);
    CHECK(failures > 10);
}
