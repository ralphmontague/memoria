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

// Short write transactions with random access to a large table: N counters,
// T transactions each incrementing one, OLTPStore and the SWMR stores (cow:
// SWMRStore, lite: its CowLite profile) against LMDB (its C API).
//
//   counters_bench <oltp|cow|lite|lmdb> <path> <sync|nosync> [n=<counters>] [txns=<T>]
//                  [mb=<file MiB>] [cache=<MiB>] [seed=<S>] [heap] [ring] [batch=<K>]
//
// Phase 1, the fill: one transaction appends keys 0..n-1 in order, values 0,
// and commits durably. Memoria's stores: Map<BigInt, BigInt> (the registry has no
// Map<UBigInt, UBigInt>; the same leaf layout, 8-byte keys and values),
// append in batches of 10,000. LMDB: MDB_INTEGERKEY, mdb_put with MDB_APPEND.
//
// Phase 2, the updates: T transactions, each finds a random counter, adds 1
// and commits. The same key sequence for both. OLTPStore: with_value (one
// descent). LMDB: a cursor, MDB_SET_KEY, mdb_cursor_put with MDB_CURRENT.
//   ring:   Memoria's I/O on the thread's io_uring, as in msqld (the main
//           context reaps); else pwritev2 and fdatasync.
//
//   batch:  K increments in a transaction (1 by default).
//           tps counts transactions.
//
//   sync:   Memoria a consistency point every commit; LMDB as by default.
//   nosync: Memoria commits without a consistency point; LMDB MDB_NOSYNC.
//
// The check: a scan of the table, n counters whose sum is T.
//
// The file is made at its full size first (Memoria: SWMRParams(mb);
// LMDB: posix_fallocate after the create). Written bytes are the thread's
// write syscalls' (/proc/thread-self/io, wchar) over phase 2, a commit's
// mean. `heap`: the thread allocates from a CPU heap.

#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/memoria.hpp>
#include <memoria/core/memory/heaps.hpp>
#include <memoria/core/io/io_ring.hpp>

#include <lmdb.h>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

using namespace memoria;

namespace {

using MapT = Map<BigInt, BigInt>;
using Clock = std::chrono::steady_clock;

struct Options {
    std::string kind, path;
    bool sync{true};
    uint64_t n{10'000'000};
    uint64_t txns{1'000'000};
    uint64_t mb{4096};
    uint64_t cache_mb{2048};
    uint64_t batch{1};
    uint64_t seed{42};
};

double secs_since(Clock::time_point t0) {
    return std::chrono::duration<double>(Clock::now() - t0).count();
}

uint64_t written_bytes()
{
    std::ifstream in("/proc/thread-self/io");
    std::string key;
    uint64_t value = 0;
    while (in >> key >> value) {
        if (key == "wchar:") return value;
    }
    return 0;
}

struct Result {
    double fill_s{};
    std::vector<float> lat_ns;
    double update_s{};
    uint64_t written{};
    uint64_t count{};
    uint64_t sum{};
};

void report(const Options& o, Result& r)
{
    std::sort(r.lat_ns.begin(), r.lat_ns.end());
    auto pct = [&](double p) { return r.lat_ns[std::min(r.lat_ns.size() - 1, size_t(p * double(r.lat_ns.size())))] / 1000.0; };
    const bool ok = r.count == o.n && r.sum == o.txns * o.batch;
    std::printf("%s %s fill_s=%.3f tps=%.0f p50_us=%.2f p99_us=%.2f written_kb_per_commit=%.2f count=%llu sum=%llu %s\n",
                o.kind.c_str(), o.sync ? "sync" : "nosync", r.fill_s, double(o.txns) / r.update_s, pct(0.50), pct(0.99),
                double(r.written) / double(o.txns) / 1024.0, (unsigned long long)r.count, (unsigned long long)r.sum,
                ok ? "ok" : "CHECK FAILED");
}

void remove_files(const std::string& path)
{
    std::error_code ec;
    std::filesystem::remove(path, ec);
    std::filesystem::remove(path + "-lock", ec);
}

template <typename StorePtr>
Result run_memoria(const Options& o, StorePtr store)
{
    Result r;
    ApiProfileCtrID<CoreApiProfile> id;

    auto t0 = Clock::now();
    value_or_throw(store->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        auto map = create<MapT>(snp, MapT{});
        id = map->name();
        int64_t next = 0;
        const int64_t n = int64_t(o.n);
        map->append([&](auto& buf) {
            for (int64_t end = std::min(n, next + 10'000); next < end; next++) {
                buf.keys().append(next);
                buf.values().append(int64_t{0});
            }
            return next == n;
        });
    }));
    r.fill_s = secs_since(t0);

    const ConsistencyPoint cp = o.sync ? ConsistencyPoint::YES : ConsistencyPoint::NO;
    std::mt19937_64 rng(o.seed);
    r.lat_ns.reserve(o.txns);
    const uint64_t w0 = written_bytes();
    t0 = Clock::now();
    for (uint64_t t = 0; t < o.txns; t++) {
        const auto tc = Clock::now();
        value_or_throw(store->write([&](auto& snp) {
            snp.set_consistency_point(cp);
            auto map = find<MapT>(snp, id);
            for (uint64_t b = 0; b < o.batch; b++) {
                const int64_t key = int64_t(rng() % o.n);
                map->with_value(key, [](auto v) { return decltype(v){*v + 1}; });
            }
        }));
        r.lat_ns.push_back(float(std::chrono::duration<double, std::nano>(Clock::now() - tc).count()));
    }
    r.update_s = secs_since(t0);
    r.written = written_bytes() - w0;

    {
        auto map = find<MapT>(store->open(), id);
        map->for_each_chunk([&](auto keys, auto values) {
            r.count += keys.size();
            for (auto v: values) r.sum += uint64_t(v);
        });
    }
    store->close();
    return r;
}

void mdb_ok(int rc, const char* what)
{
    if (rc != MDB_SUCCESS) {
        std::fprintf(stderr, "%s: %s\n", what, mdb_strerror(rc));
        std::exit(1);
    }
}

Result run_lmdb(const Options& o)
{
    remove_files(o.path);
    Result r;
    MDB_env* env = nullptr;
    mdb_ok(mdb_env_create(&env), "mdb_env_create");
    mdb_ok(mdb_env_set_mapsize(env, size_t(o.mb) << 20), "mdb_env_set_mapsize");
    mdb_ok(mdb_env_open(env, o.path.c_str(), MDB_NOSUBDIR | (o.sync ? 0 : MDB_NOSYNC), 0644), "mdb_env_open");
    mdb_filehandle_t fd;
    mdb_ok(mdb_env_get_fd(env, &fd), "mdb_env_get_fd");
    if (::posix_fallocate(fd, 0, off_t(o.mb) << 20) != 0) {
        std::fprintf(stderr, "posix_fallocate failed\n");
        std::exit(1);
    }

    MDB_dbi dbi;
    auto t0 = Clock::now();
    {
        MDB_txn* txn;
        mdb_ok(mdb_txn_begin(env, nullptr, 0, &txn), "mdb_txn_begin");
        mdb_ok(mdb_dbi_open(txn, nullptr, MDB_INTEGERKEY | MDB_CREATE, &dbi), "mdb_dbi_open");
        uint64_t zero = 0;
        for (size_t k = 0; k < o.n; k++) {
            MDB_val key{sizeof(k), &k}, val{sizeof(zero), &zero};
            mdb_ok(mdb_put(txn, dbi, &key, &val, MDB_APPEND), "mdb_put");
        }
        mdb_ok(mdb_txn_commit(txn), "mdb_txn_commit");
        // The fill durable in both modes.
        mdb_ok(mdb_env_sync(env, 1), "mdb_env_sync");
    }
    r.fill_s = secs_since(t0);

    std::mt19937_64 rng(o.seed);
    r.lat_ns.reserve(o.txns);
    const uint64_t w0 = written_bytes();
    t0 = Clock::now();
    for (uint64_t t = 0; t < o.txns; t++) {
        const auto tc = Clock::now();
        MDB_txn* txn;
        mdb_ok(mdb_txn_begin(env, nullptr, 0, &txn), "mdb_txn_begin");
        MDB_cursor* cur;
        mdb_ok(mdb_cursor_open(txn, dbi, &cur), "mdb_cursor_open");
        for (uint64_t b = 0; b < o.batch; b++) {
            size_t k = size_t(rng() % o.n);
            MDB_val key{sizeof(k), &k}, val;
            mdb_ok(mdb_cursor_get(cur, &key, &val, MDB_SET_KEY), "mdb_cursor_get");
            uint64_t v;
            std::memcpy(&v, val.mv_data, sizeof(v));
            v++;
            MDB_val nv{sizeof(v), &v};
            mdb_ok(mdb_cursor_put(cur, &key, &nv, MDB_CURRENT), "mdb_cursor_put");
        }
        mdb_cursor_close(cur);
        mdb_ok(mdb_txn_commit(txn), "mdb_txn_commit");
        r.lat_ns.push_back(float(std::chrono::duration<double, std::nano>(Clock::now() - tc).count()));
    }
    r.update_s = secs_since(t0);
    r.written = written_bytes() - w0;

    {
        MDB_txn* txn;
        mdb_ok(mdb_txn_begin(env, nullptr, MDB_RDONLY, &txn), "mdb_txn_begin");
        MDB_cursor* cur;
        mdb_ok(mdb_cursor_open(txn, dbi, &cur), "mdb_cursor_open");
        MDB_val key, val;
        for (int rc = mdb_cursor_get(cur, &key, &val, MDB_FIRST); rc == MDB_SUCCESS;
             rc = mdb_cursor_get(cur, &key, &val, MDB_NEXT)) {
            uint64_t v;
            std::memcpy(&v, val.mv_data, sizeof(v));
            r.count++;
            r.sum += v;
        }
        mdb_cursor_close(cur);
        mdb_txn_abort(txn);
    }
    mdb_env_close(env);
    return r;
}

}   // namespace

int main(int argc, char** argv)
{
    if (argc < 4) {
        std::fprintf(stderr, "usage: counters_bench <oltp|cow|lite|lmdb> <path> <sync|nosync> [n=N] [txns=T] [mb=MiB] [cache=MiB] "
                             "[seed=S] [heap] [ring] [batch=K]\n");
        return 2;
    }
    Options o;
    o.kind = argv[1];
    o.path = argv[2];
    o.sync = std::string_view(argv[3]) == "sync";
    bool heap = false, ringed = false;
    for (int c = 4; c < argc; c++) {
        std::string_view a = argv[c];
        auto num = [&](std::string_view p) { return std::strtoull(argv[c] + p.size(), nullptr, 10); };
        if (a == "heap") heap = true;
        else if (a == "ring") ringed = true;
        else if (a.starts_with("n=")) o.n = num("n=");
        else if (a.starts_with("txns=")) o.txns = num("txns=");
        else if (a.starts_with("mb=")) o.mb = num("mb=");
        else if (a.starts_with("cache=")) o.cache_mb = num("cache=");
        else if (a.starts_with("seed=")) o.seed = num("seed=");
        else if (a.starts_with("batch=")) o.batch = num("batch=");
        else {
            std::fprintf(stderr, "unknown option %s\n", argv[c]);
            return 2;
        }
    }
    if (heap) {
        memory::start_heaps({.cpus = 1, .reserve_per_cpu = size_t{64} << 30});
        memory::bind_thread(0, memory::Routing::MALLOC);
    }
    InitMemoriaExplicit();
    // Before the store: its driver takes the thread's ring.
    std::unique_ptr<io::IoRing> ring;
    std::optional<io::IoRing::Binding> binding;
    if (ringed) {
        ring = value_or_throw(io::IoRing::make(256));
        binding.emplace(*ring);
    }
    Result r;
    const auto params = SWMRParams(o.mb).cache_size(o.cache_mb << 20);
    if (o.kind != "lmdb") remove_files(o.path);
    if (o.kind == "oltp") r = run_memoria(o, create_oltp_store(o.path, params));
    else if (o.kind == "cow") r = run_memoria(o, create_swmr_store(o.path, params));
    else if (o.kind == "lite") r = run_memoria(o, create_lite_swmr_store(o.path, params));
    else if (o.kind == "lmdb") r = run_lmdb(o);
    else {
        std::fprintf(stderr, "unknown kind %s\n", o.kind.c_str());
        return 2;
    }
    report(o, r);
    return r.count == o.n && r.sum == o.txns * o.batch ? 0 : 1;
}
