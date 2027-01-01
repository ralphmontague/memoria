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

// What actors cost (docs/actors-shard-design.md, 10): rule machines of one type, a clerk's rules, in shards.
//
//   actors_bench one ACTORS [MESSAGES=200000] [A_TURN=1000] [KEEP=256] [LOADED=10000] [DIR=/dev/shm]
//     one shard, by hand: instructions and time a message, sent to an actor by chance, so many before each turn; the file; an open after a crash
//   actors_bench many ACTORS [SECONDS=3] [SHARDS=0] [CLIENTS=0] [DIR=/dev/shm] [WARM=0]
//     all shards with their threads, one for each CPU: messages a second, each durable; CLIENTS: so many wait for one answer each at a time;
//     WARM: seconds before the measurement, in which the file gets its size (on ext4 the first write of a block makes its flush dearer)
//
// ACTORS_BENCH_LIST is Shard::Settings::queue_bytes in MB, 0 for no list (docs/actor-queues-design.md).
// With ACTORS_BENCH_LOG in the environment the shards have logs (docs/shard-log-design.md); its number, if not 0, is the MB of a log after which a
// store makes a point.

#include <memoria/actors/machine_body.hpp>
#include <memoria/actors/shard.hpp>
#include <memoria/actors/shards.hpp>
#include <memoria/core/memory/heaps.hpp>
#include <memoria/sql/datalog.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

using namespace memoria;
using namespace memoria::actors;
namespace fs = std::filesystem;

namespace {

template <typename T>
T must(Expected<T> v)
{
    if (!v) {
        std::fprintf(stderr, "%s\n", to_string(v.error()).c_str());
        std::exit(1);
    }
    if constexpr (!std::is_void_v<T>) return std::move(*v);
}

struct Counter {
    int fd{-1};
    Counter()
    {
        perf_event_attr a{};
        a.type = PERF_TYPE_HARDWARE;
        a.size = sizeof(a);
        a.config = PERF_COUNT_HW_INSTRUCTIONS;
        a.exclude_kernel = 1;
        a.exclude_hv = 1;
        fd = int(::syscall(SYS_perf_event_open, &a, 0, -1, -1, 0));
    }
    uint64_t now() const
    {
        uint64_t v = 0;
        return fd >= 0 && ::read(fd, &v, sizeof(v)) == sizeof(v) ? v : 0;
    }
};

double memory_mb()
{
    std::ifstream in("/proc/self/statm");
    double pages = 0, resident = 0;
    in >> pages >> resident;
    return resident * double(::sysconf(_SC_PAGESIZE)) / 1e6;
}

// Written by the process to a disk. Nothing in memory (/dev/shm) counts.
double written()
{
    rusage u{};
    ::getrusage(RUSAGE_SELF, &u);
    return double(u.ru_oublock) * 512;
}

const char* const CLERK = R"(
.decl placed(id: number, amount: float) event
.decl paid(id: number) event
.decl open(id: number, amount: float) state
.decl total(amount: float) state
.decl letter(id: number, amount: float) action
+open(i, a) :- placed(i, a).
-open(i, a) :- paid(i), open(i, a).
+total(a) :- paid(i), open(i, a), !total(_).
-total(b), +total(a + b) :- paid(i), open(i, a), total(b).
letter(i, a) :- paid(i), open(i, a), a > 90.
)";

Maker clerks()
{
    const auto program = sql::parse_datalog(CLERK, "clerk.dl");
    if (!program) std::exit(1);
    auto m = std::make_unique<circuit::Machine>();
    must(m->declare(*program));
    for (const auto& r: program->rules) must(m->add(r, "clerk.dl"));
    const auto kind = must(MachineKind::make(must(circuit::MachineType::make(std::move(m))), {}));
    return [kind](std::string_view, uint64_t actor) { return MachineKind::body(kind, actor); };
}

// An order is placed, and later the same is paid.
Bytes nth(uint64_t n, uint64_t x)
{
    const int64_t id = int64_t(n / 2);
    return n % 2 ? message("paid", std::vector<ValueRow>{{id}}) : message("placed", std::vector<ValueRow>{{id, double(x % 100)}});
}

struct Took { double instructions, us; };
template <typename Fn>
Took took(const Counter& c, uint64_t n, Fn&& fn)
{
    const auto t = std::chrono::steady_clock::now();
    const uint64_t a = c.now();
    fn();
    return {double(c.now() - a) / double(n), std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t).count() / double(n)};
}

void log_or_not(Shard::Settings& settings)
{
    if (const char* const mb = std::getenv("ACTORS_BENCH_LOG")) {
        settings.log = true;
        if (const uint64_t n = std::strtoull(mb, nullptr, 10)) settings.point_bytes = n << 20;
    }
    if (const char* const mb = std::getenv("ACTORS_BENCH_LIST")) settings.queue_bytes = std::strtoull(mb, nullptr, 10) << 20;
}

int one(uint64_t actors, uint64_t messages, uint64_t a_turn, uint64_t keep, uint64_t loaded, const fs::path& file)
{
    const Counter counter;
    const Maker maker = clerks();
    Shard::Settings settings;
    settings.cache_mb = 256;
    settings.keep_entries = keep;
    settings.loaded = loaded;
    settings.turn = a_turn;
    log_or_not(settings);
    auto shard = must(Shard::open(file, settings, maker));
    std::vector<uint64_t> all(actors), sent(actors);
    const double before = memory_mb();
    const auto made = took(counter, actors, [&] {
        for (uint64_t i = 0; i < actors; i++) {
            all[i] = must(shard->make("clerk"));
            if (i % 1000 == 999) must(shard->turn(1));
        }
        must(shard->turn(1));
    });
    std::printf("%llu actors: made in %.0f instructions, %.1f us each; %zu in memory, %.1f KB each\n", (unsigned long long)actors, made.instructions, made.us,
                shard->stats().loaded, (memory_mb() - before) * 1e3 / double(std::max<size_t>(shard->stats().loaded, 1)));
    std::mt19937_64 dice(1);
    uint64_t went = 0;
    const auto run = [&](uint64_t n) {
        for (uint64_t i = 0; i < n; i++) {
            const uint64_t a = dice() % actors;
            must(shard->send(all[a], nth(sent[a]++, dice() % 100)));
            if (i % a_turn == a_turn - 1) {
                must(shard->turn(int64_t(i)));
                if (i / a_turn % 16 == 0) {
                    uint64_t last = 0;
                    must(shard->outgoing(0, [&](const Shard::Out& o) { last = o.number; went++; return true; }));
                    shard->taken(last);
                }
            }
        }
        while (shard->busy()) must(shard->turn(int64_t(n)));
    };
    run(messages / 4);
    const auto s0 = shard->stats();
    const double w0 = written();
    const auto of = took(counter, messages, [&] { run(messages); });
    const auto s1 = shard->stats();
    const double bytes = (written() - w0) / double(messages);
    std::printf("  a message, %llu a turn: %.0f instructions, %.2f us; %.3f states written and %.3f bodies loaded for each; memory %.0f MB, the file %.1f MB; %.0f bytes written; the list %.1f MB, %llu put aside\n",
                (unsigned long long)a_turn, of.instructions, of.us, double(s1.states - s0.states) / double(messages), double(s1.loads - s0.loads) / double(messages), memory_mb(),
                double(fs::file_size(file)) / 1e6, bytes, double(s1.listed) / 1e6, (unsigned long long)s1.aside);
    shard.reset();
    uint64_t again = 0;
    const auto open = took(counter, 1, [&] {
        shard = must(Shard::open(file, settings, maker));
        while (shard->busy()) must(shard->turn(int64_t(messages)));
        again = shard->stats().again;
    });
    std::printf("  an open after a crash, till all is caught up: %.0f ms, %llu entries taken again; %llu messages went out\n", open.us / 1e3, (unsigned long long)again,
                (unsigned long long)went);
    must(shard->keep());
    shard.reset();
    const auto clean = took(counter, 1, [&] { shard = must(Shard::open(file, settings, maker)); });
    std::printf("  an open after keep(): %.1f ms\n", clean.us / 1e3);
    shard.reset();
    fs::remove(file);
    fs::remove(file.string() + ".log");
    return 0;
}

int many(uint64_t actors, double seconds, size_t count, uint64_t clients, const fs::path& directory, double warm)
{
    std::atomic<uint64_t> done{}, went{};
    Shards::Settings settings;
    settings.shards = count;
    settings.shard.cache_mb = 64;
    settings.heaps = 0;
    log_or_not(settings.shard);
    memory::start_heaps({.cpus = uint32_t(usable_cpus().size())});
    auto shards = must(Shards::open(directory, settings, clerks(), [&](uint64_t, const Shard::Out&) { went.fetch_add(1, std::memory_order_relaxed); return true; }));
    std::vector<uint64_t> all(actors);
    std::atomic<uint64_t> made{};
    for (uint64_t i = 0; i < actors; i++) {
        shards->make("clerk", [&, i](Expected<uint64_t> a) { all[i] = must(std::move(a)); made.fetch_add(1); });
    }
    while (made.load() < actors) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const uint64_t threads = clients ? clients : 4;
    std::atomic<bool> stop{}, measured{};
    std::vector<std::thread> senders;
    std::vector<std::vector<double>> waits(threads);
    for (uint64_t c = 0; c < threads; c++) {
        senders.emplace_back([&, c] {
            std::mt19937_64 dice(c + 1);
            std::vector<uint64_t> sent(actors);
            std::atomic<int64_t> under_way{};
            // Each client has its own actors.
            while (!stop.load(std::memory_order_relaxed)) {
                const uint64_t a = dice() % ((actors + threads - 1 - c) / threads) * threads + c;
                Bytes m = nth(sent[a]++, dice() % 100);
                if (clients) {
                    const auto t = std::chrono::steady_clock::now();
                    must(shards->send(all[a], std::move(m)));
                    if (measured.load(std::memory_order_relaxed)) waits[c].push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t).count());
                    done.fetch_add(1, std::memory_order_relaxed);
                }
                else {
                    while (under_way.load(std::memory_order_relaxed) > 20'000) std::this_thread::yield();
                    under_way.fetch_add(1);
                    shards->send(all[a], std::move(m), [&](Expected<void> st) {
                        must(std::move(st));
                        done.fetch_add(1, std::memory_order_relaxed);
                        under_way.fetch_sub(1);
                    });
                }
            }
            while (under_way.load() > 0) std::this_thread::yield();
        });
    }
    std::this_thread::sleep_for(std::chrono::duration<double>(warm));
    measured.store(true);
    const auto f0 = shards->flushes();
    const auto t0 = std::chrono::steady_clock::now();
    const uint64_t n0 = done.load();
    std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
    const uint64_t n = done.load() - n0;
    const auto f = shards->flushes();
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    stop.store(true);
    for (auto& t: senders) t.join();
    shards->rest();
    uint64_t turns = 0, taken = 0, points = 0;
    for (const auto& st: shards->stats()) {
        turns += st.shard.commits;
        taken += st.shard.taken;
        points += st.shard.points;
    }
    struct stat file{};
    (void)::stat((directory / "shards.data").c_str(), &file);
    const double on_disk = double(file.st_blocks) * 512;
    std::printf("%zu shards on %zu threads, %llu actors: %.0f messages a second, %.1f in a commit", shards->size(), shards->threads(), (unsigned long long)actors, double(n) / s,
                double(taken) / double(turns));
    if (clients) {
        std::vector<double> w;
        for (auto& x: waits) w.insert(w.end(), x.begin(), x.end());
        std::ranges::sort(w);
        std::printf("; %llu clients, one waits %.0f us, 99 %%: %.0f us, 99.9 %%: %.0f us, at most %.0f us", (unsigned long long)clients, w[w.size() / 2], w[w.size() * 99 / 100],
                    w[w.size() * 999 / 1000], w.back());
    }
    std::printf("; %.0f flushes a second, each for %.1f; the file %.0f MB; %llu went out\n", double(f.made - f0.made) / s, double(f.asked - f0.asked) / double(std::max<uint64_t>(f.made - f0.made, 1)),
                on_disk / 1e6, (unsigned long long)went.load());
    if (settings.shard.log) std::printf("  with logs; %llu points\n", (unsigned long long)points);
    must(shards->stop());
    shards.reset();
    fs::remove_all(directory);
    return 0;
}

}

int main(int argc, char** argv)
{
    const auto arg = [&](int i, double otherwise) { return argc > i ? std::atof(argv[i]) : otherwise; };
    const std::string mode = argc > 2 ? argv[1] : "";
    const auto place = [&](int i) { return fs::path(argc > i ? argv[i] : "/dev/shm") / std::format("actors-bench-{}", ::getpid()); };
    if (mode == "one") return one(uint64_t(arg(2, 0)), uint64_t(arg(3, 200'000)), uint64_t(arg(4, 1000)), uint64_t(arg(5, 256)), uint64_t(arg(6, 10'000)), place(7));
    if (mode == "many") return many(uint64_t(arg(2, 0)), arg(3, 3), size_t(arg(4, 0)), uint64_t(arg(5, 0)), place(6), arg(7, 0));
    std::fprintf(stderr, "usage: actors_bench one ACTORS [MESSAGES] [A_TURN] [KEEP] [LOADED] [DIR]\n       actors_bench many ACTORS [SECONDS] [SHARDS] [CLIENTS] [DIR] [WARM]\n");
    return 2;
}
