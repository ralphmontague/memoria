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


// What copies of shards cost (docs/shard-copies-design.md, SC-b and SC-c): servers in one process, each with a directory, threads and a reactor's thread of its own,
// connected by HRPC over the loopback.
//
//   copies_bench SERVERS SHARDS CLIENTS [SECONDS=4] [DIR=/dev/shm] [WARM=2] [THREADS=8] [LOST=0] [ANY=0] [AWAY=0] [SETTLED=3000] [ASKS=0] [KEYS]
//     SERVERS: 1 is shards with logs and nobody else. Each client waits for one answer at a time, from whoever leads the shard. THREADS: of each server.
//     LOST: so many times in turn a server that leads something goes without a word, and comes back a second later: how long nobody answers for its shards.
//     Less than 0: it stops as it should, and hands its shards over before.
//     ANY: 1: the clients ask any server, which passes the call on if another one leads.
//     AWAY: each shard has so many MB. A server that leads nothing goes away until the others' logs have forgotten what it lacks, and gets the states
//     when it comes back: how long that takes, and how long the clients wait meanwhile.
//     SETTLED: Shards::Others::settled in ms, 0 with AWAY if it is not given.
//     ASKS: of 100 calls so many are questions (Shards::ask()), which change nothing.
//     KEYS: a directory with group.crt, node-N.crt and node-N.key ("DNS:node-N"): the connections are QUIC with certificates (docs/group-links-design.md).

#include <memoria/actors/hrpc_links.hpp>
#include <memoria/actors/shards.hpp>
#include <memoria/circuit/packed.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/core/memory/heaps.hpp>
#include <memoria/reactor/application.hpp>
#ifdef MEMORIA_LINKS_QUIC
#include <memoria/quic/tls.hpp>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <mutex>
#include <optional>
#include <random>
#include <thread>
#include <vector>

#include <csignal>
#include <ctime>
#include <unistd.h>

using namespace memoria;
using namespace memoria::actors;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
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

// Adds what it gets, and says the sum to the outside.
struct Sum final: Body {
    uint64_t n{};
    Expected<bool> open(circuit::Shelf& shelf) override
    {
        bool there = false;
        LOGOS_TRY_VOID(shelf.each(0, 1, [&](int64_t, std::span<const uint8_t> v) -> Expected<bool> {
            n = circuit::PackReader(v).number();
            return there = true;
        }));
        return there;
    }
    Expected<void> take(const Entry& e, std::vector<Message>& out) override
    {
        n += circuit::PackReader(e.bytes).number();
        circuit::PackWriter w;
        w.number(n);
        out.push_back({OUTSIDE, std::move(w.out)});
        return {};
    }
    Expected<Bytes> answer(std::span<const uint8_t>) override
    {
        circuit::PackWriter w;
        w.number(n);
        return std::move(w.out);
    }
    std::optional<int64_t> wake() const override { return std::nullopt; }
    size_t bytes() const override { return 100; }
    Expected<void> write(circuit::Shelf& shelf) override
    {
        circuit::PackWriter w;
        w.number(n);
        return shelf.put(0, w.out);
    }
    void done(bool) noexcept override {}
};

// Has as many MB as it was told, in rows of 1000 bytes that can't be packed.
struct Load final: Body {
    uint64_t rows{}, add{};
    Expected<bool> open(circuit::Shelf& shelf) override
    {
        bool there = false;
        LOGOS_TRY_VOID(shelf.each(0, 1, [&](int64_t, std::span<const uint8_t> v) -> Expected<bool> {
            rows = circuit::PackReader(v).number();
            return there = true;
        }));
        return there;
    }
    Expected<void> take(const Entry& e, std::vector<Message>&) override
    {
        add += circuit::PackReader(e.bytes).number() * 1000;
        return {};
    }
    std::optional<int64_t> wake() const override { return std::nullopt; }
    size_t bytes() const override { return 100; }
    Expected<void> write(circuit::Shelf& shelf) override
    {
        for (; add; add--) {
            std::mt19937_64 dice(++rows);
            std::array<uint64_t, 125> row;
            for (uint64_t& x: row) x = dice();
            LOGOS_TRY_VOID(shelf.put(int64_t(rows), std::span(reinterpret_cast<const uint8_t*>(row.data()), sizeof(row))));
        }
        circuit::PackWriter w;
        w.number(rows);
        return shelf.put(0, w.out);
    }
    void done(bool) noexcept override {}
};

double cpu_of_this_thread()
{
    timespec t{};
    (void)::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return double(t.tv_sec) + double(t.tv_nsec) / 1e9;
}

struct Server {
    std::mutex lock;
    std::shared_ptr<Shards> shards;
    std::shared_ptr<HrpcLinks> links;
    std::shared_ptr<Shards> get()
    {
        const std::lock_guard guard(lock);
        return shards;
    }
};

}

int main(int argc, char** argv)
{
    const auto arg = [&](int i, double otherwise) { return argc > i ? std::atof(argv[i]) : otherwise; };
    const size_t servers = size_t(arg(1, 0)), shards = size_t(arg(2, 1)), clients = size_t(arg(3, 64));
    if (!servers || !shards || !clients || servers > 5) {
        std::fprintf(stderr, "usage: copies_bench SERVERS SHARDS CLIENTS [SECONDS] [DIR] [WARM] [THREADS] [LOST] [ANY] [AWAY] [SETTLED] [ASKS] [KEYS]\n");
        return 2;
    }
    const double seconds = arg(4, 4), warm = arg(6, 2);
    const fs::path directory = fs::path(argc > 5 ? argv[5] : "/dev/shm") / std::format("copies-bench-{}", ::getpid());
    const size_t threads = std::min(size_t(arg(7, 8)), shards), lost = size_t(std::abs(arg(8, 0)));
    const bool stops = arg(8, 0) < 0;
    const bool any = arg(9, 0) != 0;
    const uint64_t away = uint64_t(arg(10, 0));
    const std::chrono::milliseconds settled(int64_t(arg(11, away ? 0 : 3000)));        // Others::settled; that server is to lead nothing
    const uint64_t asks = uint64_t(arg(12, 0));
    const std::string keys = argc > 13 ? argv[13] : "";
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::signal(SIGPIPE, SIG_IGN);
    fs::create_directories(directory);
    memory::start_heaps({.cpus = uint32_t(servers + servers * threads)});
#ifdef MEMORIA_LINKS_QUIC
    if (!keys.empty()) must(quic::init_tls());
#endif
    reactor::Application::Settings as;
    as.threads = uint32_t(servers);
    reactor::Application app(as);
    app.start_engines(true);

    std::vector<Server> all(servers);
    std::vector<std::atomic<double>> spent(servers);
    std::map<uint64_t, HrpcLinks::Address> addresses;
    for (size_t i = 0; i < servers; i++) addresses[i + 1] = {"127.0.0.1", uint16_t(20'000 + ::getpid() % 10'000 + int(i)), keys.empty() ? "" : std::format("node-{}", i + 1)};
    const auto cpus = usable_cpus();
    const auto open = [&](size_t i) {
        Shards::Settings s;
        s.shards = shards;
        s.threads = threads;
        s.shard.cache_mb = 64;
        s.shard.log = true;
        s.heaps = int(servers + i * threads);
        for (size_t k = 0; k < threads; k++) s.cpus.push_back(cpus[(i * threads + k) % cpus.size()]);
        s.leaving = [&spent, i] { spent[i] += cpu_of_this_thread(); };
        std::shared_ptr<HrpcLinks> links;
        if (servers > 1) {
            HrpcLinks::Settings l;
            l.group = "bench";
            l.self = i + 1;
            l.shards = shards;
            l.servers = addresses;
            l.plain = keys.empty();
            if (!keys.empty()) {
                l.authority = keys + "/group.crt";
                l.certificate = std::format("{}/node-{}.crt", keys, i + 1);
                l.key = std::format("{}/node-{}.key", keys, i + 1);
            }
            l.build = "bench";
            l.cpu = int(i);
            links = must(HrpcLinks::make(l));
            s.others = Shards::Others{.group = "bench", .self = i + 1, .servers = {}, .links = links};
            s.others->settled = settled;
            if (away) {
                s.others->keep = 100;
                s.shard.point_bytes = 128 << 10;
            }
            for (const auto& [id, a]: addresses) s.others->servers.push_back(id);
        }
        std::shared_ptr<Shards> opened = must(Shards::open((directory / std::to_string(i + 1)).string(), s, [](std::string_view type, uint64_t) -> Expected<std::unique_ptr<Body>> {
            if (type == "load") return std::make_unique<Load>();
            return std::make_unique<Sum>();
        },
            [](uint64_t, const Shard::Out&) { return true; }));
        const std::lock_guard guard(all[i].lock);
        all[i].shards = std::move(opened);
        all[i].links = std::move(links);
    };
    const auto close = [&](size_t i) {
        std::shared_ptr<Shards> s;
        std::shared_ptr<HrpcLinks> l;
        {
            const std::lock_guard guard(all[i].lock);
            s = std::exchange(all[i].shards, nullptr);
            l = std::exchange(all[i].links, nullptr);
        }
        while (s.use_count() > 1) std::this_thread::yield();
    };
    for (size_t i = 0; i < servers; i++) open(i);
    // Whoever leads it, or nobody.
    const auto leader = [&](uint64_t shard) -> std::pair<size_t, std::shared_ptr<Shards>> {
        for (size_t i = 0; i < servers; i++) {
            auto s = all[i].get();
            if (s && (servers == 1 || s->leader(shard) == i + 1)) return {i, std::move(s)};
        }
        return {};
    };
    const auto call = [&](uint64_t shard, auto&& fn, std::optional<size_t> at = {}) {
        while (true) {
            if (const auto s = at ? all[*at].get() : leader(shard).second) if (auto r = fn(*s); r || (error_code(r.error()) != ErrorCode::REFUSED && error_code(r.error()) != ErrorCode::CLOSED)) return must(std::move(r));
            std::this_thread::sleep_for(100us);
        }
    };
    // Some actors in each shard.
    constexpr size_t EACH = 100;
    std::vector<std::vector<uint64_t>> actors(shards);
    for (uint64_t shard = 0; shard < shards; shard++) {
        while (actors[shard].size() < EACH) {
            const uint64_t a = call(shard, [](Shards& s) { return s.make("sum"); });
            if (actors[shard_of(a)].size() < EACH) actors[shard_of(a)].push_back(a);
        }
    }
    for (uint64_t shard = 0; away && shard < shards; shard++) {
        uint64_t a;
        do a = call(shard, [](Shards& s) { return s.make("load"); });
        while (shard_of(a) != shard);
        for (uint64_t mb = 0; mb < away; mb++) {
            call(shard, [&](Shards& s) {
                circuit::PackWriter w;
                w.number(1);
                return s.send(a, std::move(w.out));
            });
        }
    }
    std::atomic<bool> stop{}, measured{};
    std::atomic<uint64_t> done{};
    std::vector<std::vector<double>> waits(clients);
    std::mutex waits_lock;
    const auto said = [&](const char* when, double s) {
        std::vector<double> w;
        {
            const std::lock_guard guard(waits_lock);
            for (auto& x: waits) {
                w.insert(w.end(), x.begin(), x.end());
                x.clear();
            }
        }
        std::ranges::sort(w);
        if (w.empty()) return;
        std::printf("%s: %.2f s, %.0f answers a second, one waits %.2f ms, 99 %%: %.2f ms, at most %.1f ms\n", when, s, double(w.size()) / s, w[w.size() / 2] / 1e3, w[w.size() * 99 / 100] / 1e3, w.back() / 1e3);
    };
    std::vector<std::thread> senders;
    for (size_t c = 0; c < clients; c++) senders.emplace_back([&, c] {
        std::mt19937_64 dice(c + 1);
        while (!stop.load(std::memory_order_relaxed)) {
            const uint64_t shard = dice() % shards, a = actors[shard][dice() % EACH];
            const auto t = Clock::now();
            const auto at = any ? std::optional<size_t>(dice() % servers) : std::nullopt;
            if (dice() % 100 < asks) call(shard, [&](Shards& s) { return s.ask(a, {}); }, at);
            else call(shard, [&](Shards& s) {
                circuit::PackWriter w;
                w.number(dice() % 1000);
                return s.send(a, std::move(w.out));
            }, at);
            if (measured.load(std::memory_order_relaxed)) {
                const double us = std::chrono::duration<double, std::micro>(Clock::now() - t).count();
                const auto guard = away ? std::unique_lock(waits_lock) : std::unique_lock<std::mutex>();
                waits[c].push_back(us);
            }
            done.fetch_add(1, std::memory_order_relaxed);
        }
    });
    std::this_thread::sleep_for(std::chrono::duration<double>(warm));
    std::vector<size_t> leads(servers);
    for (uint64_t shard = 0; shard < shards; shard++) if (const auto l = leader(shard); l.second) leads[l.first]++;
    if (lost) {
        for (size_t k = 0; k < lost; k++) {
            size_t one = 0;
            while (true) {
                const auto l = leader(k % shards);
                one = l.first;
                if (l.second) break;
            }
            auto t = Clock::now();
            if (stops) {
                must(all[one].get()->stop());
                std::printf("the server %zu took %.0f ms to stop\n", one + 1, std::chrono::duration<double, std::milli>(Clock::now() - t).count());
            }
            close(one);
            if (!stops) t = Clock::now();
            while (true) {
                const auto l = leader(k % shards);
                if (l.second && l.second->send(actors[k % shards][0], [] { circuit::PackWriter w; w.number(1); return std::move(w.out); }())) break;
                std::this_thread::sleep_for(1ms);
            }
            std::printf("the server %zu %s: the shard %zu answers after %.0f ms\n", one + 1, stops ? "stops" : "is lost", size_t(k % shards), std::chrono::duration<double, std::milli>(Clock::now() - t).count());
            std::this_thread::sleep_for(1s);
            open(one);
            std::this_thread::sleep_for(3s);
        }
    }
    if (away) {
        size_t one = 0;
        while (one < servers && leads[one]) one++;
        if (one == servers) {
            std::fprintf(stderr, "each server leads something: once more\n");
            std::_Exit(3);
        }
        const auto pass = [&](const char* when, auto&& over) {
            measured = true;
            const auto t = Clock::now();
            while (!over(std::chrono::duration<double>(Clock::now() - t).count())) std::this_thread::sleep_for(1ms);
            measured = false;
            said(when, std::chrono::duration<double>(Clock::now() - t).count());
        };
        pass("all are there", [&](double s) { return s > seconds; });
        close(one);
        const uint64_t before = done;
        pass("one is away", [&](double s) { return s > seconds && done - before > 20'000 * shards; });
        open(one);
        pass("it gets its states", [&](double t) {
            if (t > 25) {
                for (const auto& s: all[one].get()->stats()) std::fprintf(stderr, "failed %d why '%s' useless '%s' loss '%s' again %d\n", int(s.failed), s.why.c_str(), s.useless.c_str(), s.loss.c_str(), int(s.opened_again));
                std::_Exit(4);
            }
            return std::ranges::all_of(all[one].get()->stats(), [](const auto& s) { return s.replaced > 0; });
        });
        pass("they are there", [&](double s) { return s > seconds; });
    }
    measured = true;
    const auto t0 = Clock::now();
    const uint64_t n0 = done;
    std::vector<Shards::Flushes> f0;
    for (auto& x: all) f0.push_back(x.get()->flushes());
    std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
    const uint64_t n = done - n0;
    const double s = std::chrono::duration<double>(Clock::now() - t0).count();
    for (size_t i = 0; i < servers; i++) {
        const auto f = all[i].get()->flushes();
        f0[i] = {f.asked - f0[i].asked, f.made - f0[i].made};
    }
    stop = true;
    for (auto& t: senders) t.join();
    std::vector<double> w;
    for (const auto& x: waits) w.insert(w.end(), x.begin(), x.end());
    std::ranges::sort(w);
    std::printf("%zu servers, %zu shards on %zu threads each, %zu clients: %.0f answers a second, one waits %.2f ms, 99 %%: %.2f ms, at most %.1f ms\n", servers, shards, threads, clients, double(n) / s,
                w[w.size() / 2] / 1e3, w[w.size() * 99 / 100] / 1e3, w.back() / 1e3);
    for (size_t i = 0; i < servers; i++) {
        const auto l = all[i].links;
        const auto st = l ? l->stats() : HrpcLinks::Stats{};
        must(all[i].get()->stop());
        close(i);
        std::printf("  the server %zu led %zu shards; its shards' threads took %.1f us of CPU for each answer of all", i + 1, leads[i], spent[i] * 1e6 / double(done));
        std::printf("; %.0f flushes a second for %.0f that asked", double(f0[i].made) / s, double(f0[i].asked) / s);
        if (l) std::printf("; %llu messages in %llu batches, %.0f MB, %llu lost", (unsigned long long)st.messages, (unsigned long long)st.batches, double(st.bytes) / 1e6, (unsigned long long)st.lost);
        std::printf("\n");
    }
    app.stop();
    fs::remove_all(directory);
    std::fflush(nullptr);
    return 0;
}
