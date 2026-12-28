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

// One device for many stores, and one flush for all that wait: laws SD1 to SD6 (docs/shared-device-design.md, 5).

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/store/device/shared_device.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <random>
#include <thread>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

using namespace memoria;
using namespace memoria::store;
using Catch::Matchers::ContainsSubstring;

namespace {

constexpr size_t B = 4096;

template <typename T>
T must(Expected<T> v)
{
    if (!v) throw std::runtime_error(std::string(v.error().message()));
    if constexpr (!std::is_void_v<T>) return std::move(*v);
}

struct TempDir {
    std::filesystem::path dir{std::filesystem::temp_directory_path() / ("memoria-shared-" + std::to_string(std::random_device{}()) + "-" + std::to_string(::getpid()))};
    TempDir() { std::filesystem::create_directories(dir); }
    ~TempDir() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
    const std::filesystem::path& path() const { return dir; }
};

AlignedBuffer filled(size_t size, uint64_t seed)
{
    AlignedBuffer b(size);
    std::mt19937_64 dice(seed);
    for (size_t i = 0; i + 8 <= size; i += 8) {
        const uint64_t v = dice();
        std::memcpy(b.data() + i, &v, 8);
    }
    return b;
}

// Hands everything on to a device that somebody else keeps.
struct Lent: BlockDevice {
    BlockDevice& to;
    explicit Lent(BlockDevice& d): to(d) {}
    size_t alignment() const noexcept override { return to.alignment(); }
    uint64_t size() const noexcept override { return to.size(); }
    Expected<void> read(uint64_t p, std::span<uint8_t> o) override { return to.read(p, o); }
    Expected<void> write(uint64_t p, std::span<const uint8_t> i) override { return to.write(p, i); }
    Expected<void> barrier() override { return to.barrier(); }
    Expected<void> grow(uint64_t n) override { return to.grow(n); }
    Expected<void> discard(uint64_t p, uint64_t n) override { return to.discard(p, n); }
    std::string describe() const override { return to.describe(); }
    DeviceLimits limits() const noexcept override { return to.limits(); }
};

// Its flushes take a while and are counted at both ends; the one numbered `fails` fails, and those after it do not.
struct Slow final: Lent {
    std::atomic<uint64_t> begun{}, ended{};
    std::atomic<int> now{};
    std::atomic<bool> two{};
    uint64_t fails{~uint64_t{0}};
    using Lent::Lent;
    Expected<void> barrier() override
    {
        if (now.fetch_add(1)) two = true;
        const uint64_t n = begun.fetch_add(1) + 1;
        std::this_thread::sleep_for(std::chrono::microseconds(300));
        now.fetch_sub(1);
        if (n == fails) return make_error(ErrorCode::IO, "the disk lost it");
        ended.store(n);
        return {};
    }
};

}

TEST_CASE("shared device: parts are devices of their own, whatever the others do (SD1, SD2)", "[device][shared]")
{
    TempDir dir;
    for (const bool file: {false, true}) {
        for (uint64_t seed = 1; seed <= 6; seed++) {
            std::mt19937_64 dice(seed);
            const auto pick = [&](uint64_t n) { return dice() % n; };
            const uint64_t parts = 1 + pick(5), chunk = (1 + pick(4)) * B;
            const auto path = dir.path() / std::to_string(seed);
            RamDevice ram(0);
            const auto base = [&](bool create) -> BlockDevicePtr {
                if (!file) return std::make_unique<Lent>(ram);
                return must(FileDevice::open(path, {.create = create}));
            };
            auto shared = must(SharedDevice::make(base(true), parts, chunk));
            std::vector<BlockDevicePtr> part;
            std::vector<std::vector<uint8_t>> model(parts);
            for (uint64_t i = 0; i < parts; i++) {
                const uint64_t n = pick(6) * B;
                part.push_back(must(shared->make_part(i, n)));
                model[i].resize(n);
                CHECK(part[i]->size() == n);
            }
            must(shared->seal());
            for (int step = 0; step < 300; step++) {
                const uint64_t i = pick(parts), blocks = model[i].size() / B;
                auto& m = model[i];
                const uint64_t from = blocks ? pick(blocks) : 0, n = blocks ? 1 + pick(blocks - from) : 0;
                switch (pick(blocks ? 7 : 1)) {
                case 0: {
                    if (blocks > 40) break;
                    const uint64_t size = m.size() + pick(5) * B;
                    must(part[i]->grow(size));
                    if (part[i]->size() == size) m.resize(size);
                    REQUIRE(part[i]->size() == m.size());
                    break;
                }
                case 1: {                       // a vector of pieces, and with a flush
                    const auto b = filled(n * B, dice());
                    std::vector<std::span<const uint8_t>> segs;
                    for (uint64_t k = 0; k < n;) {
                        const uint64_t some = 1 + pick(n - k);
                        segs.push_back(b.span().subspan(k * B, some * B));
                        k += some;
                    }
                    must(part[i]->writev(from * B, segs, pick(2)));
                    std::memcpy(m.data() + from * B, b.data(), b.size());
                    break;
                }
                case 2:
                case 3: {
                    const auto b = filled(n * B, dice());
                    must(part[i]->write(from * B, b.span()));
                    std::memcpy(m.data() + from * B, b.data(), b.size());
                    break;
                }
                case 4: {
                    must(part[i]->discard(from * B, n * B));    // what is read there is no matter until it is written
                    const auto b = filled(n * B, dice());
                    must(part[i]->write(from * B, b.span()));
                    std::memcpy(m.data() + from * B, b.data(), b.size());
                    break;
                }
                case 5: {
                    AlignedBuffer b(n * B);
                    const uint64_t cut = pick(n + 1) * B;
                    const std::span<uint8_t> segs[] = {b.span().subspan(0, cut), b.span().subspan(cut)};
                    must(part[i]->readv(from * B, segs));
                    REQUIRE(std::memcmp(b.data(), m.data() + from * B, b.size()) == 0);
                    break;
                }
                default: {
                    AlignedBuffer b(B);
                    CHECK_FALSE(part[i]->read(m.size(), b.span()));             // past the size, L2
                    CHECK_FALSE(part[i]->write(m.size(), b.span()));
                }
                }
                if (step == 150) {              // opened again: as large as what is there, and not smaller than it was
                    part.clear();
                    shared.reset();
                    shared = must(SharedDevice::open(base(false)));
                    REQUIRE(shared->parts() == parts);
                    for (uint64_t k = 0; k < parts; k++) {
                        part.push_back(shared->part(k));
                        REQUIRE(part[k]->size() >= model[k].size());
                        model[k].resize(part[k]->size());
                    }
                }
            }
            for (uint64_t i = 0; i < parts; i++) {
                AlignedBuffer all(model[i].size());
                must(part[i]->read(0, all.span()));
                CHECK(std::memcmp(all.data(), model[i].data(), all.size()) == 0);
            }
            CHECK_THAT(part[0]->describe(), ContainsSubstring("part 0 of"));
        }
    }
}

TEST_CASE("shared device: a part that grows alone takes its own space only", "[device][shared]")
{
    // A disk, if the build directory is on one: tmpfs has holes as well.
    TempDir dir;
    auto shared = must(SharedDevice::make(must(FileDevice::open(dir.path() / "f", {.create = true})), 10, 1 << 20));
    auto one = must(shared->make_part(3, 8 << 20));
    struct stat st{};
    REQUIRE(::stat((dir.path() / "f").c_str(), &st) == 0);
    CHECK(st.st_size == (1 + 70 + 4) << 20);
    CHECK(uint64_t(st.st_blocks) * 512 <= (9 << 20) + (1 << 16));
}

TEST_CASE("shared device: a bounded base bounds its parts", "[device][shared]")
{
    AlignedBuffer region((1 << 20) + 7 * B);
    auto shared = must(SharedDevice::make(std::make_unique<RamDevice>(region.span()), 3, B));
    auto part = must(shared->make_part(2, 2 * B));
    CHECK(part->max_size() == 2 * B);
    const auto st = part->grow(3 * B);
    REQUIRE_FALSE(st);
    CHECK(error_code(st.error()) == ErrorCode::OUT_OF_SPACE);
    CHECK(part->size() == 2 * B);
}

TEST_CASE("shared device: a barrier covers its caller, and is shared (SD3, SD4)", "[device][shared]")
{
    RamDevice ram(0);
    auto own = std::make_unique<Slow>(ram);
    Slow& slow = *own;
    constexpr uint64_t N = 8, ROUNDS = 60;
    auto shared = must(SharedDevice::make(std::move(own), N, B));
    std::vector<BlockDevicePtr> parts;
    for (uint64_t i = 0; i < N; i++) parts.push_back(must(shared->make_part(i, 4 * B)));
    must(shared->seal());
    const auto s0 = shared->stats();
    std::atomic<int> early{};
    std::vector<std::thread> threads;
    for (uint64_t i = 0; i < N; i++) {
        threads.emplace_back([&, i] {
            const auto b = filled(B, i);
            for (uint64_t k = 0; k < ROUNDS; k++) {
                must(parts[i]->write(k % 4 * B, b.span()));
                const uint64_t before = slow.begun.load();
                must(parts[i]->barrier());
                if (slow.ended.load() <= before) early++;       // one that began after the call has ended
            }
        });
    }
    for (auto& t: threads) t.join();
    const auto s = shared->stats();
    CHECK(early == 0);
    CHECK_FALSE(slow.two.load());                               // never two at once
    CHECK(s.barriers - s0.barriers == N * ROUNDS);
    CHECK(s.flushes - s0.flushes <= N * ROUNDS / 2);            // 8 threads, 480 barriers: far fewer flushes
}

TEST_CASE("shared device: a lone caller pays one flush for each barrier", "[device][shared]")
{
    RamDevice ram(0);
    auto shared = must(SharedDevice::make(std::make_unique<Lent>(ram), 2, B));
    auto part = must(shared->make_part(0, B));
    const auto s0 = shared->stats();
    for (int i = 0; i < 10; i++) must(part->barrier());
    CHECK(shared->stats().flushes - s0.flushes == 10);
    CHECK(shared->stats().barriers - s0.barriers == 10);
}

TEST_CASE("shared device: a flush waits for those in the middle of their writes, and for nobody else (SD7)", "[device][shared]")
{
    RamDevice ram(0);
    auto shared = must(SharedDevice::make(std::make_unique<Slow>(ram), 3, 64 * B));
    std::vector<BlockDevicePtr> parts;
    for (uint64_t i = 0; i < 3; i++) parts.push_back(must(shared->make_part(i, 64 * B)));
    must(shared->seal());
    const auto b = filled(B, 1);
    const auto quiet = [] { std::this_thread::sleep_for(std::chrono::milliseconds(2)); };

    // A part that wrote and went on to something else: the others go on without it, for as long as it likes.
    must(parts[0]->write(0, b.span()));
    quiet();
    for (int i = 0; i < 10; i++) must(parts[1]->barrier());
    CHECK(shared->stats().held == 0);
    // Its own writes are no reason to wait.
    must(parts[0]->write(0, b.span()));
    must(parts[0]->barrier());
    CHECK(shared->stats().held == 0);

    // One writes block after block: whoever flushes then waits a little, and the writer does not hold it for ever.
    std::atomic<bool> stop{}, writes{};
    std::thread writer([&] {
        for (uint64_t k = 0; !stop; k++) {
            must(parts[0]->write(k % 64 * B, b.span()));
            writes = true;
        }
    });
    while (!writes) std::this_thread::yield();
    for (int i = 0; i < 20; i++) must(parts[1]->barrier());
    stop = true;
    writer.join();
    CHECK(shared->stats().held > 0);

    // A part that goes takes its writes with it.
    must(parts[2]->write(0, b.span()));
    must(parts[0]->barrier());
    const auto before = shared->stats().held;
    must(parts[2]->write(0, b.span()));
    parts[2].reset();
    must(parts[1]->barrier());
    CHECK(shared->stats().held == before);
}

TEST_CASE("shared device: a flush that failed is told to all, for good (SD5)", "[device][shared]")
{
    RamDevice ram(0);
    auto own = std::make_unique<Slow>(ram);
    Slow& slow = *own;
    auto shared = must(SharedDevice::make(std::move(own), 4, B));
    std::vector<BlockDevicePtr> parts;
    for (uint64_t i = 0; i < 4; i++) parts.push_back(must(shared->make_part(i, B)));
    must(shared->seal());
    slow.fails = slow.begun + 3;
    std::vector<std::thread> threads;
    std::atomic<int> told{};
    for (uint64_t i = 0; i < 3; i++) {
        threads.emplace_back([&, i] {
            for (int k = 0; k < 50; k++) {
                if (auto st = parts[i]->barrier(); !st) {
                    told += error_code(st.error()) == ErrorCode::IO && std::string(st.error().message()).find("the disk lost it") != std::string::npos;
                    return;
                }
            }
        });
    }
    for (auto& t: threads) t.join();
    CHECK(told == 3);
    // The fourth did not wait then. The disk's next flush would succeed, and it is not asked.
    const auto st = parts[3]->barrier();
    REQUIRE_FALSE(st);
    CHECK_THAT(std::string(st.error().message()), ContainsSubstring("the disk lost it"));
}

TEST_CASE("shared device: made whole or not at all, and a damaged header is an error (SD6)", "[device][shared]")
{
    const auto why = [](RamDevice& ram) {
        auto d = SharedDevice::open(std::make_unique<Lent>(ram));
        return d ? std::string("open") : std::string(d.error().message());
    };
    RamDevice ram(0);
    CHECK_THAT(why(ram), ContainsSubstring("has no stores, or their making was cut"));
    {
        auto d = must(SharedDevice::make(std::make_unique<Lent>(ram), 2, B));
        must(d->make_part(0, B));
        CHECK_THAT(why(ram), ContainsSubstring("has no stores, or their making was cut"));
        must(d->seal());
    }
    CHECK(why(ram) == "open");
    for (const size_t at: {8, 16, 24, 32}) {            // the version, the parts, the chunk, the check
        AlignedBuffer block(B);
        must(ram.read(0, block.span()));
        block.data()[at] ^= 1;
        must(ram.write(0, block.span()));
        CHECK_THAT(why(ram), ContainsSubstring("its header is damaged"));
        block.data()[at] ^= 1;
        must(ram.write(0, block.span()));
    }
    must(ram.write(0, filled(B, 1).span()));
    CHECK_THAT(why(ram), ContainsSubstring("is no device of many stores"));
    {
        auto d = must(SharedDevice::make(std::make_unique<Lent>(ram), 3, B));     // made anew: the old one is gone at once
        CHECK_THAT(why(ram), ContainsSubstring("has no stores, or their making was cut"));
    }
    for (const auto& [parts, chunk]: {std::pair<uint64_t, uint64_t>{0, B}, {SharedDevice::MAX_PARTS + 1, B}, {2, 0}, {2, B + 512}}) {
        const auto d = SharedDevice::make(std::make_unique<Lent>(ram), parts, chunk);
        REQUIRE_FALSE(d);
        CHECK_THAT(std::string(d.error().message()), ContainsSubstring("there are 1 to 65536 parts, and a chunk is a multiple of 4096"));
    }
}

// Two OLTP stores commit in turns on one device, which stops at each of its operations: each store opens and has what was committed, or the
// commit that was under way.
TEST_CASE("shared device: stores on its parts, with a crash at any operation", "[device][shared][crash]")
{
    using Numbers = Map<BigInt, BigInt>;
    const auto id = ApiProfileCtrID<CoreApiProfile>::make_random();
    constexpr uint64_t STORES = 2, COMMITS = 6;
    const auto params = SWMRParams().cache_size(1 << 20);

    RamDevice start(0);
    {
        auto d = must(SharedDevice::make(std::make_unique<Lent>(start), STORES, 1 << 20));
        for (uint64_t i = 0; i < STORES; i++) {
            auto s = create_oltp_store(must(d->make_part(i, 4 << 20)), params);
            must(s->write([&](auto& txn) {
                txn.set_consistency_point(ConsistencyPoint::YES);
                memoria::create<Numbers>(txn, Numbers(), id);
            }));
        }
        must(d->seal());
    }
    // What a run told as committed, by store, until the device stopped.
    const auto run = [&](CrashDevice& dev) {
        std::vector<uint64_t> told(STORES);
        try {
            auto d = SharedDevice::open(std::make_unique<Lent>(dev));
            if (!d) return told;
            std::vector<SharedPtr<IOLTPStore<CoreApiProfile>>> stores;
            for (uint64_t i = 0; i < STORES; i++) stores.push_back(open_oltp_store((*d)->part(i), params));
            for (uint64_t k = 1; k <= COMMITS && !dev.crashed(); k++) {
                for (uint64_t i = 0; i < STORES; i++) {
                    const auto st = stores[i]->write([&](auto& txn) {
                        txn.set_consistency_point(ConsistencyPoint::YES);
                        const auto ctr = memoria::find<Numbers>(txn, id);
                        for (uint64_t n = 0; n < 200; n++) ctr->upsert_key(int64_t(k * 1000 + n), int64_t(k * (i + 1)));
                    });
                    if (st) told[i] = k;
                }
            }
        }
        catch (...) {}          // a store that could not open or close
        return told;
    };
    uint64_t operations = 0;
    {
        CrashDevice dev(start.bytes(), 0);
        CHECK(run(dev) == std::vector<uint64_t>(STORES, COMMITS));
        operations = dev.operations();
    }
    REQUIRE(operations > STORES * COMMITS * 4);
    uint64_t under_way = 0;
    for (uint64_t at = 1; at <= operations; at++) {
        CrashDevice dev(start.bytes(), at);
        const auto told = run(dev);
        for (const auto mode: {CrashDevice::Mode::kill, CrashDevice::Mode::lose}) {
            const auto image = dev.survivor(mode);
            RamDevice after(image.size());
            AlignedBuffer copy(image.size());
            std::memcpy(copy.data(), image.data(), image.size());
            must(after.write(0, copy.span()));
            auto d = must(SharedDevice::open(std::make_unique<Lent>(after)));
            for (uint64_t i = 0; i < STORES; i++) {
                auto s = open_oltp_store(d->part(i), params);
                const auto ctr = memoria::find<Numbers>(s->open(), id);
                const uint64_t size = uint64_t(ctr->size());
                REQUIRE(size % 200 == 0);
                const uint64_t has = size / 200;
                INFO("stopped at " << at << ", store " << i << ": told " << told[i] << ", has " << has);
                REQUIRE((has == told[i] || has == told[i] + 1));
                under_way += has != told[i];
                if (has) {
                    const auto last = ctr->find(int64_t(has * 1000 + 199));
                    REQUIRE(last->is_found(int64_t(has * 1000 + 199)));
                    REQUIRE(int64_t(last->current_value()) == int64_t(has * (i + 1)));
                }
            }
        }
    }
    CHECK(under_way > 0);
}
