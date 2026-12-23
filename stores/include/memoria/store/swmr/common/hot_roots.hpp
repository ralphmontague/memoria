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
#include <memoria/core/strings/format.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <type_traits>

namespace memoria {

// The roots of the containers that change now, in an OLTP store's snapshot
// superblock (docs/hot-roots.md). They are not in the directory.
template <typename CtrID, typename BlockID>
class SWMRHotRoots {
public:
    // 400 bytes. Cow's IDs are longer; its stores count references and use none.
    static constexpr size_t CAPACITY = 392 / (sizeof(CtrID) + sizeof(BlockID) + sizeof(Hash128));

    struct Entry {
        CtrID ctr_id;
        BlockID root;
        Hash128 hash;       // zero while the running snapshot changes the root (R1)
    };

private:
    uint64_t size_;
    Entry entries_[CAPACITY];

public:
    size_t size() const noexcept { return size_; }
    bool full() const noexcept { return size_ == CAPACITY; }

    std::span<Entry> entries() noexcept { return {entries_, size_}; }
    std::span<const Entry> entries() const noexcept { return {entries_, size_}; }

    Entry* find(const CtrID& ctr_id) noexcept
    {
        for (Entry& e: entries()) {
            if (e.ctr_id == ctr_id) {
                return &e;
            }
        }
        return nullptr;
    }
    const Entry* find(const CtrID& ctr_id) const noexcept {
        return const_cast<SWMRHotRoots*>(this)->find(ctr_id);
    }

    // There is a free entry, and the container has none.
    void add(const CtrID& ctr_id, const BlockID& root, const Hash128& hash) noexcept {
        entries_[size_++] = Entry{ctr_id, root, hash};
    }

    void remove(Entry* entry) noexcept
    {
        *entry = entries_[--size_];
        entries_[size_] = Entry{};
    }

    // Loaded data: what is wrong with it, or empty (H-L4).
    std::string problem() const
    {
        if (size_ > CAPACITY) {
            return fmt::format("it has {} hot roots, {} at most", size_, CAPACITY);
        }
        for (size_t c = 0; c < size_; c++)
        {
            if (!entries_[c].root.is_set()) {
                return fmt::format("the hot container {} has no root", entries_[c].ctr_id);
            }
            if (find(entries_[c].ctr_id) != &entries_[c]) {
                return fmt::format("the hot container {} is there twice", entries_[c].ctr_id);
            }
        }
        return {};
    }
};

}
