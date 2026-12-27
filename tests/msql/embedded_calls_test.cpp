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

// embedded::run() and Call::on_caller() many times: the calling thread is woken each time
// (a lost wake-up hung msql's \copy about once in 10,000 runs). A wake-up is lost when the
// store the caller waits for is still in the CPU's store buffer while the reactor looks for
// waiters: writes to memory out of the caches before it keep it there. With a release store
// this stops within some 10,000 calls.

#include <memoria/sql/embedded.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

#include <unistd.h>

namespace {

namespace embedded = memoria::sql::embedded;

constexpr uint32_t Calls = 400'000;
constexpr size_t Lines = size_t(4) << 20;   // 256 MiB of cache lines, more than the caches have

struct Random {
    uint32_t r;
    uint32_t operator()(uint32_t bound)
    {
        r ^= r << 13;
        r ^= r >> 17;
        r ^= r << 5;
        return r % bound;
    }
};

struct alignas(64) Line {
    uint64_t v;
};

void write_cold(std::vector<Line>& lines, Random& random)
{
    for (int i = 0; i < 48; i++) lines[random(uint32_t(lines.size()))].v = random.r;
}

void pause_up_to(Random& random, uint32_t ns)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::nanoseconds(random(ns));
    while (std::chrono::steady_clock::now() < end) {}
}

}

int main()
{
    const int home = embedded::place();
    if (home < 0) {
        std::puts("no reactors");
        return 1;
    }
    std::atomic<uint32_t> done{0};
    std::atomic<uint64_t> callbacks{0};

    // A hang is reported, not waited for: the reactors cannot be stopped under a call.
    std::thread([&done] {
        uint32_t last = 0;
        for (int idle = 0; idle < 10;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            const uint32_t now = done.load();
            idle = now == last ? idle + 1 : 0;
            last = now;
        }
        std::printf("call %u: the calling thread is not woken\n", last);
        std::fflush(stdout);
        _exit(1);
    }).detach();

    std::vector<Line> lines(Lines);
    Random random{2463534242u}, of_caller{88172645u};
    uint64_t expected = 0, ended = 0;
    for (uint32_t i = 0; i < Calls; i++) {
        const uint32_t n = of_caller(3);
        expected += n;
        const bool ran = embedded::run(home, [&](embedded::Call& c) {
            pause_up_to(random, 4000);
            for (uint32_t k = 0; k < n; k++) {
                write_cold(lines, random);
                c.on_caller([&] {
                    callbacks.fetch_add(1, std::memory_order_relaxed);
                    pause_up_to(of_caller, 4000);
                });
            }
            write_cold(lines, random);
            ended++;
        });
        if (!ran) {
            std::printf("call %u did not run\n", i);
            return 1;
        }
        done.store(i + 1);
    }
    if (ended != Calls || callbacks.load() != expected) {
        std::printf("%llu calls ended of %u, %llu callbacks of %llu\n", (unsigned long long)ended, Calls,
                    (unsigned long long)callbacks.load(), (unsigned long long)expected);
        return 1;
    }
    return 0;
}
