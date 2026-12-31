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

// What commits that are confirmed later cost an OLTP store
// (docs/confirmed-points-design.md): a Map<BigInt, BigInt> of 100000 entries,
// commits of KEYS random upserts each, a consistency point every 64 commits
// where one can be made. WAITING commits wait at any moment: each commit
// confirms the one WAITING before it. `plain` is the store without the mode.
// After the commits those that wait are taken back.
//
// Instructions are the thread's own in user mode, by perf_event_open(); 0
// where the kernel does not give them.
//
// usage: confirmed_bench plain|shown|WAITING [COMMITS=20000] [KEYS=5] [DIR=/dev/shm]

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/memoria.hpp>

#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <random>
#include <string>

using namespace memoria;

namespace {

using MapT       = Map<BigInt, BigInt>;
using SnapshotID = ApiProfileSnapshotID<CoreApiProfile>;
using StoreP     = SharedPtr<IOLTPStore<CoreApiProfile>>;

UID256 map_id() {
    UID256 id(0x0fb7000000000001ull, 0x0fb7000000000001ull, 0x0fb7000000000001ull, 0x0fb7000000000001ull);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

class Instructions {
    int fd_;
public:
    Instructions()
    {
        perf_event_attr attr{};
        attr.type = PERF_TYPE_HARDWARE;
        attr.size = sizeof(attr);
        attr.config = PERF_COUNT_HW_INSTRUCTIONS;
        attr.exclude_kernel = 1;
        attr.exclude_hv = 1;
        fd_ = int(syscall(SYS_perf_event_open, &attr, 0, -1, -1, 0));
    }
    ~Instructions() { if (fd_ >= 0) ::close(fd_); }

    uint64_t now() const
    {
        uint64_t value = 0;
        return fd_ >= 0 && ::read(fd_, &value, sizeof(value)) == sizeof(value) ? value : 0;
    }
};

SnapshotID commit(const StoreP& store, std::mt19937_64& rng, int keys)
{
    SnapshotID id;
    value_or_throw(store->write([&](auto& snp) {
        auto map = find<MapT>(snp, map_id());
        for (int k = 0; k < keys; k++) {
            map->upsert_key(int64_t(rng() % 100000), int64_t(rng()));
        }
        id = snp.snapshot_id();
    }));
    return id;
}

// A store of an older build has no such mode: `plain` works there too.
template <typename Params>
bool set_apart(Params& params)
{
    if constexpr (requires { params.confirmed_apart(); }) {
        params.confirmed_apart();
        return true;
    }
    return false;
}

template <typename Store>
void confirm(Store& store, const SnapshotID& id)
{
    if constexpr (requires { store.confirm(id); }) value_or_throw(store.confirm(id));
}

template <typename Params>
bool set_shown(Params& params)
{
    if constexpr (requires { params.shown_apart(); }) {
        params.shown_apart();
        return true;
    }
    return false;
}

template <typename Store>
void show(Store& store)
{
    if constexpr (requires { store.show(); }) value_or_throw(store.show());
}

template <typename Store>
void go_back(Store& store)
{
    if constexpr (requires { store.go_back(); }) value_or_throw(store.go_back());
}

}

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::fprintf(stderr, "usage: confirmed_bench plain|shown|WAITING [COMMITS=20000] [KEYS=5] [DIR=/dev/shm]\n");
        return 1;
    }
    const bool apart = std::strcmp(argv[1], "plain") != 0;
    // Each commit is confirmed and shown (docs/shown-commits-design.md).
    const bool shows = std::strcmp(argv[1], "shown") == 0;
    const size_t waiting = apart && !shows ? size_t(std::atoll(argv[1])) : 0;
    const int commits = argc > 2 ? std::atoi(argv[2]) : 20000;
    const int keys = argc > 3 ? std::atoi(argv[3]) : 5;
    const std::string path = std::string(argc > 4 ? argv[4] : "/dev/shm") + "/confirmed-bench-" + std::to_string(::getpid());

    SWMRParams params(1024);
    if ((apart && !set_apart(params)) || (shows && !set_shown(params))) {
        std::fprintf(stderr, "this build has no such mode\n");
        return 1;
    }
    auto store = create_oltp_store(U8String(path), params);
    store->set_cp_timeout(-1);
    store->set_cp_allocation_threshold(uint64_t(1) << 40);
    store->set_cp_snapshot_threshold(64);

    std::deque<SnapshotID> wait;
    value_or_throw(store->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::YES);
        auto map = create(snp, MapT(), map_id());
        for (int64_t k = 0; k < 100000; k++) map->upsert_key(k, k);
        wait.push_back(snp.snapshot_id());
    }));

    std::mt19937_64 rng(7);
    auto run = [&](int n) {
        for (int c = 0; c < n; c++) {
            wait.push_back(commit(store, rng, keys));
            if (wait.size() > waiting) {
                if (apart) confirm(*store, wait[wait.size() - 1 - waiting]);
                if (shows) show(*store);
                wait.pop_front();
            }
        }
    };
    // The queue and the cache as they stay.
    run(int(waiting) * 2 + 2000);

    const Instructions counter;
    auto t0 = std::chrono::steady_clock::now();
    const uint64_t i0 = counter.now();
    run(commits);
    const uint64_t i1 = counter.now();
    auto t1 = std::chrono::steady_clock::now();
    std::printf("%s waiting, %d commits of %d upserts: %.0f instructions, %.2f us a commit; %llu blocks in the queue\n",
                argv[1], commits, keys, double(i1 - i0) / commits,
                std::chrono::duration<double, std::micro>(t1 - t0).count() / commits,
                static_cast<unsigned long long>(store->eviction_queue_blocks()));
    if (apart) {
        t0 = std::chrono::steady_clock::now();
        const uint64_t i2 = counter.now();
        go_back(*store);
        const uint64_t i3 = counter.now();
        t1 = std::chrono::steady_clock::now();
        std::printf("  taken back: %llu instructions, %.1f us\n",
                    static_cast<unsigned long long>(i3 - i2), std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    store->close();
    store.reset();
    std::filesystem::remove(path);
    return 0;
}
