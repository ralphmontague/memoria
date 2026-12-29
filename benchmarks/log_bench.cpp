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

// What a batch of a replicated log costs until it is durable, in three forms:
//
//   list    the container EntryLog (docs/log-list-design.md) in an OLTP store;
//           a batch is a commit with a consistency point
//   store   a heap container, Multimap<RowId, UTinyInt>, in an OLTP store; a
//           batch is a commit with a consistency point
//   append  a ring of 4 KiB blocks: a batch begins a block, each entry has its
//           index, term, length and a checksum of these and one of its body;
//           one write and one barrier. A block that was written is not
//           written again before the ring comes round.
//
// Writers are threads. Each has a part of one SharedDevice, so the flushes are
// shared in all forms. All keep the last RING batches and drop older ones.
// The first lap is not measured: blocks are in use again after it.
//
// A consistency point of a store takes two flushes, or one with
// MEMORIA_SWMR_SINGLE_FLUSH=1.
//
// `large`: one transaction of MB megabytes written to a list as it runs, in
// pieces of BYTES, a commit for each megabyte and a consistency point with the
// last one; then an open of the log, its reading, and its drop.
//
// usage: log_bench list|store|append WRITERS ENTRIES [BYTES=100] [SECONDS=4] [RING=256] [DIR=.]
//        log_bench large MB BYTES [DIR=.]

#include <memoria/store/internal/writer.hpp>
#include <memoria/api/entry_log/entry_log_api.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/multimap/rowid_multimap_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/core/tools/block_hash.hpp>
#include <memoria/store/device/shared_device.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>
#include <memoria/memoria.hpp>

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <linux/perf_event.h>
#include <sys/syscall.h>
#include <unistd.h>

using namespace memoria;

namespace {

using Clock = std::chrono::steady_clock;
using Heap  = Multimap<RowId, UTinyInt>;

constexpr uint64_t BLOCK = 4096;

template <typename T>
T must(Expected<T>&& v)
{
    if (!v) {
        std::fprintf(stderr, "log_bench: %s\n", std::string(v.error().message()).c_str());
        std::_Exit(1);
    }
    return std::move(*v);
}

void must(Expected<void>&& v)
{
    if (!v) {
        std::fprintf(stderr, "log_bench: %s\n", std::string(v.error().message()).c_str());
        std::_Exit(1);
    }
}

// This thread's, in user space.
struct Instructions {
    int fd;
    Instructions()
    {
        perf_event_attr a{};
        a.size = sizeof(a);
        a.type = PERF_TYPE_HARDWARE;
        a.config = PERF_COUNT_HW_INSTRUCTIONS;
        a.exclude_kernel = 1;
        a.exclude_hv = 1;
        fd = int(::syscall(SYS_perf_event_open, &a, 0, -1, -1, 0));
    }
    ~Instructions() { if (fd >= 0) ::close(fd); }
    uint64_t read() const
    {
        uint64_t v = 0;
        return fd >= 0 && ::read(fd, &v, sizeof(v)) == sizeof(v) ? v : 0;
    }
};

// What the process sent to the disk (not the file system's journal).
uint64_t written_bytes()
{
    std::ifstream in("/proc/self/io");
    std::string key;
    uint64_t value = 0;
    while (in >> key >> value) {
        if (key == "write_bytes:") return value;
    }
    return 0;
}

struct Args {
    std::string mode;
    uint64_t writers{1}, entries{1}, bytes{100};
    double seconds{4};
    uint64_t ring{256};
    std::string dir{"."};
};

void fill(std::vector<uint8_t>& body, uint64_t index)
{
    for (size_t i = 0; i < body.size(); i++) body[i] = uint8_t(index * 31 + i);
}

struct AppendLog {
    struct Head {
        uint64_t index, term;
        uint32_t length, entries;       // of the batch: only in its first one
        Hash128 body, self;             // `self`: of what is before it
    };
    static constexpr size_t SELF = offsetof(Head, self);

    store::BlockDevicePtr device;
    uint64_t entries, bytes, ring, step;
    store::AlignedBuffer buffer;
    std::vector<uint8_t> body;
    uint64_t index{}, batch{};

    static uint64_t step_of(const Args& a)
    {
        return (a.entries * (sizeof(Head) + a.bytes) + BLOCK - 1) / BLOCK * BLOCK;
    }

    AppendLog(store::BlockDevicePtr d, const Args& a):
        device(std::move(d)), entries(a.entries), bytes(a.bytes), ring(a.ring), step(step_of(a)),
        buffer(step), body(a.bytes)
    {
        must(device->allocate(0, ring * step));
    }

    void write()
    {
        uint8_t* p = buffer.data();
        for (uint64_t i = 0; i < entries; i++) {
            fill(body, ++index);
            Head h{};
            h.index = index;
            h.term = 1;
            h.length = uint32_t(bytes);
            h.entries = i ? 0 : uint32_t(entries);
            h.body = block_hash(body);
            uint8_t raw[SELF];
            std::memcpy(raw, &h, SELF);
            h.self = block_hash(raw);
            std::memcpy(p, &h, sizeof(h));
            std::memcpy(p + sizeof(h), body.data(), bytes);
            p += sizeof(h) + bytes;
        }
        std::memset(p, 0, size_t(buffer.data() + step - p));
        must(device->write((batch++ % ring) * step, buffer.span()));
        must(device->barrier());
    }

    // The last `ring` batches are there, whole.
    bool check()
    {
        uint64_t at = index - std::min(batch, ring) * entries;
        for (uint64_t b = batch - std::min(batch, ring); b < batch; b++) {
            must(device->read((b % ring) * step, buffer.span()));
            const uint8_t* p = buffer.data();
            for (uint64_t i = 0; i < entries; i++) {
                Head h;
                std::memcpy(&h, p, sizeof(h));
                if (h.index != ++at || h.self != block_hash({p, SELF}) ||
                    h.body != block_hash({p + sizeof(h), bytes})) return false;
                p += sizeof(h) + bytes;
            }
        }
        return at == index;
    }
};

struct StoreLog {
    SharedPtr<IOLTPStore<CoreApiProfile>> store;
    ApiProfileCtrID<CoreApiProfile> id{ApiProfileCtrID<CoreApiProfile>::make_random()};
    uint64_t entries, ring;
    std::vector<uint8_t> body;
    uint64_t index{}, batch{};

    StoreLog(store::BlockDevicePtr d, const Args& a): entries(a.entries), ring(a.ring), body(a.bytes)
    {
        store = create_oltp_store(std::move(d), SWMRParams().cache_size(uint64_t{64} << 20));
        store->set_async(false);
        auto snp = ::memoria::store::internal::begin(*store);
        create(snp, Heap(), id);
        ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
    }

    void write()
    {
        auto snp = ::memoria::store::internal::begin(*store);
        auto ctr = find<Heap>(snp, id);
        uint64_t left = entries;
        ctr->append_rows([&](auto& buffer) {
            // The rows of one batch are one append.
            for (; left; left--) {
                fill(body, ++index);
                buffer.add_row(Span<const uint8_t>(body.data(), body.size()));
            }
            return true;
        });
        if (++batch > ring) {
            const uint64_t first = (batch - ring - 1) * entries + 1;
            ctr->remove(first, first + entries);
        }
        ctr = decltype(ctr){};
        ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
    }

    bool check()
    {
        auto snp = store->open();
        auto ctr = find<Heap>(snp, id);
        const bool good = uint64_t(ctr->size()) == std::min(batch, ring) * entries &&
                          uint64_t(ctr->next_rid()) == index + 1;
        ctr = decltype(ctr){};
        snp = decltype(snp){};
        store->close();
        return good;
    }
};

struct ListLog {
    SharedPtr<IOLTPStore<CoreApiProfile>> store;
    ApiProfileCtrID<CoreApiProfile> id{ApiProfileCtrID<CoreApiProfile>::make_random()};
    uint64_t entries, ring;
    std::vector<std::vector<uint8_t>> bodies;
    std::vector<LogRecord> records;
    LogTable table;
    uint64_t index{}, batch{};

    ListLog(store::BlockDevicePtr d, const Args& a):
        entries(a.entries), ring(a.ring), bodies(a.entries, std::vector<uint8_t>(a.bytes)), records(a.entries)
    {
        store = create_oltp_store(std::move(d), SWMRParams().cache_size(uint64_t{64} << 20));
        store->set_async(false);
        auto snp = ::memoria::store::internal::begin(*store);
        table = must(create(snp, EntryLog(), id)->table());
        ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
    }

    void write()
    {
        auto snp = ::memoria::store::internal::begin(*store);
        auto log = find<EntryLog>(snp, id);
        must(log->use_table(table));
        for (uint64_t i = 0; i < entries; i++) {
            fill(bodies[i], ++index);
            records[i] = LogRecord{1, bodies[i]};
        }
        must(log->append(records));
        if (++batch > ring) {
            must(log->drop_before((batch - ring) * entries + 1));
        }
        table = must(log->table());
        log = decltype(log){};
        ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
    }

    bool check()
    {
        auto snp = store->open();
        auto log = find<EntryLog>(snp, id);
        uint64_t next = must(log->begin());
        bool good = next == index + 1 - std::min(batch, ring) * entries;
        std::vector<uint8_t> body(bodies[0].size());
        must(log->read(next, [&](const LogEntry& e, std::span<const uint8_t> data) {
            fill(body, next);
            good = good && e.index == next++ && std::ranges::equal(data, body);
            return good;
        }));
        good = good && next == index + 1;
        log = decltype(log){};
        snp = decltype(snp){};
        store->close();
        return good;
    }
};

int run_large(uint64_t megabytes, uint64_t bytes, const std::string& dir)
{
    InitMemoriaExplicit();
    const std::string path = dir + "/log-bench-" + std::to_string(::getpid()) + ".data";
    const auto id = ApiProfileCtrID<CoreApiProfile>::make_random();
    const auto params = SWMRParams().cache_size(uint64_t{64} << 20);
    auto device = must(store::FileDevice::open(path, {.create = true}));
    must(device->grow(4 << 20));
    auto store = create_oltp_store(std::move(device), params);
    store->set_async(false);
    {
        auto snp = ::memoria::store::internal::begin(*store);
        create(snp, EntryLog(), id);
        ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
    }
    auto ms = [t = Clock::now()]() mutable {
        const auto now = Clock::now();
        const double out = std::chrono::duration<double, std::milli>(now - t).count();
        t = now;
        return out;
    };

    const uint64_t pieces = (megabytes << 20) / bytes, batch = std::max<uint64_t>(1, (1 << 20) / bytes);
    std::vector<uint8_t> body(bytes, 7);
    LogTable table;
    bool has_table = false;
    Instructions counter;
    const uint64_t i0 = counter.read(), written = written_bytes();
    ms();
    double last = 0;
    for (uint64_t done = 0; done < pieces;)
    {
        std::vector<LogRecord> records;
        for (; records.size() < batch && done < pieces; done++) {
            records.push_back(LogRecord{1, body, 1, 0, done + 1 < pieces ? LogFlags::MORE : uint8_t(0)});
        }
        const auto t = Clock::now();
        auto snp = ::memoria::store::internal::begin(*store);
        auto log = find<EntryLog>(snp, id);
        if (has_table) must(log->use_table(table));
        must(log->append(records));
        table = must(log->table());
        has_table = true;
        log = decltype(log){};
        ::memoria::store::internal::commit(snp, done < pieces ? ConsistencyPoint::NO : ConsistencyPoint::YES);
        last = std::chrono::duration<double, std::milli>(Clock::now() - t).count();
    }
    const double writing = ms();
    const uint64_t instructions = counter.read() - i0;
    const double wrote = double(written_bytes() - written) / (1 << 20);
    store->close();
    store = open_oltp_store(must(store::FileDevice::open(path, {})), params);
    store->set_async(false);
    ms();
    double opening, reading;
    uint64_t seen = 0;
    {
        auto snp = store->open();
        auto log = find<EntryLog>(snp, id);
        must(log->begin());
        opening = ms();
        must(log->read_pieces(1, [&](const LogEntry&, uint64_t, std::span<const uint8_t> piece) {
            seen += piece.size();
            return true;
        }));
        reading = ms();
    }
    {
        auto snp = ::memoria::store::internal::begin(*store);
        auto log = find<EntryLog>(snp, id);
        must(log->use_table(table));
        must(log->drop_before(pieces + 1));
        log = decltype(log){};
        ::memoria::store::internal::commit(snp, ConsistencyPoint::YES);
    }
    const double dropping = ms();
    store->close();
    std::filesystem::remove(path);
    std::printf("large  %llu MB by %llu bytes: written in %.0f ms (%.0f MB to the disk, the last commit %.1f ms, %.0f instructions a piece), "
                "%llu blocks, its table made in %.1f ms, read in %.0f ms, dropped in %.1f ms%s\n",
                (unsigned long long)megabytes, (unsigned long long)bytes, writing, wrote, last, double(instructions) / double(pieces),
                (unsigned long long)table.blocks(), opening, reading, dropping,
                seen == pieces * bytes ? "" : " THE LOG IS WRONG");
    return seen == pieces * bytes ? 0 : 1;
}

template <typename Log>
int run(const Args& a)
{
    InitMemoriaExplicit();
    const std::string path = a.dir + "/log-bench-" + std::to_string(::getpid()) + ".data";
    auto base = must(store::FileDevice::open(path, {.create = true}));
    const bool direct = base->direct();
    auto device = must(store::SharedDevice::make(std::move(base), a.writers));
    std::filesystem::remove(path);      // the device holds its descriptor

    std::vector<std::unique_ptr<Log>> logs;
    for (uint64_t w = 0; w < a.writers; w++) {
        logs.push_back(std::make_unique<Log>(must(device->make_part(w, 4 << 20)), a));
    }
    must(device->seal());

    uint64_t bytes0 = 0;
    store::SharedDevice::Stats stats0;
    Clock::time_point t0;
    std::barrier start(std::ptrdiff_t(a.writers), [&]() noexcept {
        bytes0 = written_bytes();
        stats0 = device->stats();
        t0 = Clock::now();
    });
    std::vector<std::vector<float>> times(a.writers);
    std::atomic<uint64_t> instructions{};
    std::vector<std::thread> threads;
    for (uint64_t w = 0; w < a.writers; w++) {
        threads.emplace_back([&, w] {
            Log& log = *logs[w];
            for (uint64_t i = 0; i < a.ring + a.ring / 4; i++) log.write();
            start.arrive_and_wait();
            Instructions counter;
            const uint64_t i0 = counter.read();
            const auto end = t0 + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(a.seconds));
            for (auto t = Clock::now(); t < end;) {
                log.write();
                const auto now = Clock::now();
                times[w].push_back(std::chrono::duration<float, std::milli>(now - t).count());
                t = now;
            }
            instructions += counter.read() - i0;
        });
    }
    for (auto& t: threads) t.join();
    const double seconds = std::chrono::duration<double>(Clock::now() - t0).count();
    const uint64_t bytes = written_bytes() - bytes0;
    const auto stats = device->stats();

    std::vector<float> all;
    for (auto& v: times) all.insert(all.end(), v.begin(), v.end());
    std::ranges::sort(all);
    const double n = double(all.size());
    bool good = true;
    for (auto& log: logs) good = log->check() && good;
    std::printf("%-6s %2llu writers %4llu x %llu: p50 %6.2f ms, p99 %6.2f ms, %7.0f batches/s, %5.2f barriers and %5.2f flushes a batch, "
                "%6.1f KiB, %8.0f instructions%s%s\n",
                a.mode.c_str(), (unsigned long long)a.writers, (unsigned long long)a.entries, (unsigned long long)a.bytes,
                all[size_t(n * 0.5)], all[size_t(n * 0.99)], n / seconds,
                double(stats.barriers - stats0.barriers) / n, double(stats.flushes - stats0.flushes) / n,
                double(bytes) / n / 1024, double(instructions) / n,
                direct ? "" : " (not O_DIRECT)", good ? "" : " THE LOG IS WRONG");
    return good ? 0 : 1;
}

}

int main(int argc, char** argv)
{
    Args a;
    if (argc >= 4 && std::string(argv[1]) == "large") {
        return run_large(std::max(1ull, std::strtoull(argv[2], nullptr, 10)), std::max(1ull, std::strtoull(argv[3], nullptr, 10)),
                         argc > 4 ? argv[4] : ".");
    }
    if (argc < 4) {
        std::fprintf(stderr, "usage: log_bench list|store|append WRITERS ENTRIES [BYTES=100] [SECONDS=4] [RING=256] [DIR=.]\n");
        return 2;
    }
    a.mode = argv[1];
    a.writers = std::max(1ull, std::strtoull(argv[2], nullptr, 10));
    a.entries = std::max(1ull, std::strtoull(argv[3], nullptr, 10));
    if (argc > 4) a.bytes = std::strtoull(argv[4], nullptr, 10);
    if (argc > 5) a.seconds = std::strtod(argv[5], nullptr);
    if (argc > 6) a.ring = std::max(1ull, std::strtoull(argv[6], nullptr, 10));
    if (argc > 7) a.dir = argv[7];
    if (a.mode == "list") return run<ListLog>(a);
    if (a.mode == "store") return run<StoreLog>(a);
    if (a.mode == "append") return run<AppendLog>(a);
    std::fprintf(stderr, "log_bench: no mode %s\n", a.mode.c_str());
    return 2;
}
