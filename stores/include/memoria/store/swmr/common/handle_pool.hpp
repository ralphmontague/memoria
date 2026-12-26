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

#include <memoria/store/device/block_cache.hpp>

#include <cstddef>
#include <memory>
#include <new>
#include <utility>
#include <vector>

namespace memoria {

// A block handle that pins its cache block for its life.
template <typename Shared>
class PinnedShared: public Shared {
    store::CachePin pin_;
public:
    template <typename... Args>
    PinnedShared(store::CachePin&& pin, Args&&... args):
        Shared(std::forward<Args>(args)...), pin_(std::move(pin))
    {}

    const store::CachePin& pin() const noexcept { return pin_; }
};

// The memory of a writer's block handles. The store passes it from writer
// to writer (WriterState): made anew, it was an allocation and a walk over
// its free list for each of them.
template <typename T>
class HandlePool {
    struct Slot {
        alignas(T) std::byte bytes[sizeof(T)];
        Slot* next;
        bool live;
    };

    static constexpr size_t CHUNK      = 32;
    static constexpr size_t MAX_CHUNKS = 32;    // kept between writers

    std::vector<std::unique_ptr<Slot[]>> chunks_;
    Slot* free_{};
    size_t live_{};

    void thread(Slot* chunk) noexcept
    {
        for (size_t c = CHUNK; c > 0; c--) {
            chunk[c - 1].live = false;
            chunk[c - 1].next = free_;
            free_ = chunk + (c - 1);
        }
    }

    [[gnu::noinline]] void grow()
    {
        chunks_.push_back(std::make_unique_for_overwrite<Slot[]>(CHUNK));
        thread(chunks_.back().get());
    }

    static T* object(Slot* slot) noexcept {
        return std::launder(reinterpret_cast<T*>(slot->bytes));
    }

public:
    HandlePool() = default;
    HandlePool(const HandlePool&) = delete;
    HandlePool& operator=(const HandlePool&) = delete;
    ~HandlePool() noexcept { destroy_live(); }

    template <typename... Args>
    T* construct(Args&&... args)
    {
        if (!free_) [[unlikely]] {
            grow();
        }
        Slot* slot = free_;
        T* handle = new (slot->bytes) T(std::forward<Args>(args)...);
        free_ = slot->next;
        slot->live = true;
        live_++;
        return handle;
    }

    void destroy(T* handle) noexcept
    {
        handle->~T();
        Slot* slot = reinterpret_cast<Slot*>(handle);
        slot->live = false;
        slot->next = free_;
        free_ = slot;
        live_--;
    }

    size_t live() const noexcept { return live_; }

    // For the next writer: no handle stays (each holds a pin), and a
    // bounded amount of memory does.
    void recycle() noexcept
    {
        destroy_live();
        if (chunks_.size() > MAX_CHUNKS) [[unlikely]] {
            chunks_.resize(MAX_CHUNKS);
            free_ = nullptr;
            for (auto& chunk: chunks_) {
                thread(chunk.get());
            }
        }
    }

private:
    void destroy_live() noexcept
    {
        if (live_ == 0) [[likely]] {
            return;
        }
        for (auto& chunk: chunks_) {
            for (size_t c = 0; c < CHUNK; c++) {
                if (chunk[c].live) {
                    destroy(object(&chunk[c]));
                }
            }
        }
    }
};

}
