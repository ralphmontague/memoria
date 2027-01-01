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
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>

namespace memoria::store {

// The first block of a store that is bad on its disk (docs/self-healing-design.md, 6): of the store and of its read contexts on other threads.
class BlockDamage {
public:
    struct Block {
        std::string why;
        uint64_t pos{};
        uint64_t size{};
        bool unread{};              // the device gave an error for it, which may be over; else its bytes were read twice and are not what was written
        std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
    };

    // From any thread. One that is damaged for good takes the place of one that could not be read.
    void note(Block block)
    {
        const std::lock_guard guard(mutex_);
        if (first_ && (!first_->unread || block.unread)) return;
        first_ = std::move(block);
        any_ = true;
    }
    bool any() const noexcept { return any_.load(std::memory_order_relaxed); }
    std::optional<Block> first() const
    {
        const std::lock_guard guard(mutex_);
        return first_;
    }
    // It could be read after all.
    void forget(uint64_t pos)
    {
        const std::lock_guard guard(mutex_);
        if (!first_ || !first_->unread || first_->pos != pos) return;
        first_.reset();
        any_ = false;
    }

private:
    mutable std::mutex mutex_;
    std::optional<Block> first_;
    std::atomic<bool> any_{};
};

}
