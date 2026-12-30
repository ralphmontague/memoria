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

#include <memoria/replication/proof.hpp>

#include <ctime>

namespace memoria::replication {

uint64_t Proof::boot_time() noexcept
{
    timespec t{};
    ::clock_gettime(CLOCK_BOOTTIME, &t);
    return uint64_t(t.tv_sec) * 1'000'000'000 + uint64_t(t.tv_nsec);
}

void Proof::set(uint64_t term, uint64_t proved, uint64_t until) noexcept
{
    if (term != term_.load(std::memory_order_relaxed)) {
        until_.store(0, std::memory_order_seq_cst);
        proved_.store(0, std::memory_order_seq_cst);
        term_.store(term, std::memory_order_seq_cst);
    }
    if (proved != proved_.load(std::memory_order_relaxed)) {
        proved_.store(proved, std::memory_order_release);
    }
    if (until != until_.load(std::memory_order_relaxed)) {
        until_.store(until, std::memory_order_seq_cst);
    }
}

}
