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

#include <memoria/core/tools/block_hash.hpp>
#include <memoria/profiles/common/child_ref.hpp>
#include <memoria/store/swmr/common/new_blocks.hpp>
#include <memoria/store/swmr/common/allocation_pool.hpp>
#include <memoria/store/swmr/common/per_block.hpp>
#include <memoria/store/swmr/common/handle_pool.hpp>
#include <memoria/core/tools/arena_buffer.hpp>

#include <atomic>
#include <cstdint>
#include <memory>
#include <unordered_map>

namespace memoria {

// What a writer keeps in memory about the blocks it touched
// (docs/writer-block-state.md). The store passes it from one writer to the
// next: made anew it cost a small commit some 10% of its instructions, for
// the pages, the directory nodes and the pool's extents. With it go the
// buffers and the pools a writer fills: only their memory is reused, the
// writer itself is a new object.
template <typename BlockID, typename AllocationPoolT, typename CtrID,
          typename AllocationMetadataT, typename Handle, typename InstancePool>
struct WriterState {
    using Extents = ArenaBuffer<AllocationMetadataT>;

    // QUEUE reclamation (docs/oltp-store-design.md, P3).
    struct QueueRefs {
        int32_t delta{};
        bool born{};
        // content_moved_from(): its children went to another node.
        bool moved{};
    };

    struct WrittenSeal {
        Hash128 seal{};
        bool complete{};
    };

    PerBlock<BlockID, QueueRefs> queue_refs;
    PerBlock<BlockID, WrittenSeal> written;
    // QUEUE: the blocks of this snapshot its trees reach, with their seals,
    // once it is sealed (docs/oltp-single-flush-design.md, 2).
    SWMRNewBlocks new_blocks{};
    // The pool at the writer's begin, for its rollback.
    AllocationPoolT pool_checkpoint{0};

    // What the writers know of the containers used last, over commit
    // `sequence` (0: of none, a writer is open or was rolled back).
    struct Roots {
        static constexpr size_t MAX = 64;
        static constexpr uint64_t UNKNOWN = ~uint64_t{0};

        struct Kept {
            // The root the directory has for it: the next writer finds the
            // container without a look there. Null: not known, or a hot one
            // (docs/hot-roots.md).
            ChildRef<BlockID> ref{};
            // The commit that changed its root last, 0: not known.
            uint64_t changed{};
        };

        std::unordered_map<CtrID, Kept> ctrs;
        // The room a commit needs to update the directory; it need not be
        // opened to count it.
        uint64_t reserve{UNKNOWN};
        uint64_t sequence{};

        Kept& of(const CtrID& id)
        {
            if (ctrs.size() >= MAX && !ctrs.contains(id)) {
                ctrs.clear();
            }
            return ctrs[id];
        }
        uint64_t changed(const CtrID& id) const
        {
            auto ii = ctrs.find(id);
            return ii != ctrs.end() ? ii->second.changed : 0;
        }
        void forget() noexcept
        {
            ctrs.clear();
            reserve = UNKNOWN;
        }
    };
    Roots roots;

    // SWMRStoreWritableSnapshotBase's evc_queued_, evc_young_queued_ and
    // evc_young_spilled_, and what its prepare() frees.
    Extents evc_queued;
    Extents evc_young_queued;
    Extents evc_young_spilled;
    Extents evicting;
    Extents recycled;
    Extents not_recycled;

    HandlePool<Handle> handles;
    std::shared_ptr<InstancePool> instances{std::make_shared<InstancePool>()};

    // Nothing of the writer before stays but memory, a bounded amount, and
    // the roots, which say whose they are.
    void clear() noexcept
    {
        queue_refs.clear();
        written.clear();
        new_blocks.clear();
        for (Extents* extents: {&evc_queued, &evc_young_queued, &evc_young_spilled,
                                &evicting, &recycled, &not_recycled}) {
            extents->clear();
            if (extents->capacity() > MAX_EXTENTS) [[unlikely]] {
                *extents = Extents{};
            }
        }
        handles.recycle();
    }

    static constexpr size_t MAX_EXTENTS = 4096;
};

// One writer's state between two writers. A committed writer that lives on as
// a reader keeps its own, and may end on another thread than the next one
// begins on.
template <typename State>
class SpareWriterState {
    std::atomic<State*> spare_{};
public:
    SpareWriterState() = default;
    SpareWriterState(const SpareWriterState&) = delete;
    SpareWriterState& operator=(const SpareWriterState&) = delete;
    ~SpareWriterState() noexcept { delete spare_.load(std::memory_order_acquire); }

    std::unique_ptr<State> take()
    {
        std::unique_ptr<State> state(spare_.exchange(nullptr, std::memory_order_acquire));
        return state ? std::move(state) : std::make_unique<State>();
    }

    void put(std::unique_ptr<State> state) noexcept
    {
        state->clear();
        delete spare_.exchange(state.release(), std::memory_order_acq_rel);
    }
};

}
