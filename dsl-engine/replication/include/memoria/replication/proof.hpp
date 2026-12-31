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

// Whether what a server that leads its group has is the last there is (docs/replica-reads-design.md, 3).
// Its group's thread writes it, and any thread may ask. It outlives the group, which may be opened again.

#include <atomic>
#include <cstdint>
#include <functional>

namespace memoria::replication {

class Proof {
public:
    // Tests': another clock. It never goes back.
    explicit Proof(std::function<uint64_t()> clock = {}): clock_(std::move(clock)) {}

    // Nanoseconds. It goes on while the machine sleeps, and is of this machine alone.
    uint64_t now() const noexcept { return clock_ ? clock_() : boot_time(); }

    // For a state that has all that was confirmed before the term `term` and what this server confirmed in it. A snapshot of it was taken first, and `at` is
    // now() after that: the other way round the thread may have stood still in between. True: nobody else had confirmed anything by then, so the snapshot
    // lacks nothing. False: it is not known, maybe not yet.
    bool holds(uint64_t term, uint64_t at) const noexcept
    {
        const uint64_t until = until_.load(std::memory_order_seq_cst);
        const uint64_t proved = proved_.load(std::memory_order_acquire);
        return term_.load(std::memory_order_acquire) == term && (at < until || (proved && at <= proved));
    }

private:
    friend class Group;
    friend struct ProofTest;
    static uint64_t boot_time() noexcept;
    // The term first: who sees a new time sees its term.
    void set(uint64_t term, uint64_t proved, uint64_t until) noexcept;

    std::function<uint64_t()> clock_;
    std::atomic<uint64_t> term_{}, proved_{}, until_{};
};

}
