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

#pragma once

#include <atomic>
#include <cstdint>

namespace memoria::sql {

// The bytes the kept plans of a server's sessions may take together
// (docs/sql-plan-cache-design.md, M). Each session's cache takes and gives them, on its own
// thread.
class PlanBudget {
public:
    // The seconds a session's plans are left alone after their last use.
    static constexpr uint32_t Unused = 10;

    explicit PlanBudget(uint64_t limit) noexcept: limit_(limit) {}
    PlanBudget(const PlanBudget&) = delete;

    uint64_t limit() const noexcept { return limit_; }
    uint64_t used() const noexcept { return used_.load(std::memory_order_relaxed); }

    // `n` bytes, or none of them when they are not left: used() never passes limit().
    bool take(uint64_t n) noexcept
    {
        uint64_t u = used();
        do {
            if (n > limit_ || u > limit_ - n) return false;
        } while (!used_.compare_exchange_weak(u, u + n, std::memory_order_relaxed));
        return true;
    }
    void give(uint64_t n) noexcept { used_.fetch_sub(n, std::memory_order_relaxed); }

    // The time in seconds, as the server's tick last wrote it: the uses' stamps.
    uint32_t now() const noexcept { return now_.load(std::memory_order_relaxed); }
    void tick(uint32_t seconds) noexcept { now_.store(seconds, std::memory_order_relaxed); }

    // A plan could not be kept, or cost its session others: for the next seconds the unused
    // plans of idle sessions are to go until an eighth of the limit is free.
    void press() noexcept { pressed_.store(now() + 2, std::memory_order_relaxed); }
    bool pressed() const noexcept
    {
        return now() < pressed_.load(std::memory_order_relaxed) && used() > limit_ - limit_ / 8;
    }

private:
    const uint64_t limit_;
    std::atomic<uint64_t> used_{0};
    std::atomic<uint32_t> now_{0}, pressed_{0};
};

}   // namespace memoria::sql
