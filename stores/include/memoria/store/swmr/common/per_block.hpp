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

#include <memoria/core/flat_map/flat_hash_map.hpp>
#include <memoria/core/tools/uid_64.hpp>
#include <memoria/core/tools/cow.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <vector>

namespace memoria {

// A writer's state of a block, by its ID (docs/writer-block-state.md). The
// operations of a map: find(), operator[] (made with V{}), erase(), empty(),
// clear(); no iteration.
//
// A block ID that is a position (CowLite: CowBlockID<UID64>, the position in
// 4 KiB units and the level) is kept in an array by position, in pages made
// at the first write to one, under a directory of two levels. Two blocks
// alive never share a position, so an entry whose ID is not the one asked for
// is a dead block's: absent, and overwritten by operator[]. Other IDs are
// kept in a hash map.
//
// The pages are small: a commit of a few blocks scattered over the file (what
// a long reader's end leaves free) makes a page and a directory node for each,
// some 6 KiB to zero. clear() keeps some of them. The top is one pointer for 2^16 positions, 256 MiB.
template <typename BlockID, typename V>
class PerBlock {
    ska::flat_hash_map<BlockID, V> map_;
public:
    V* find(const BlockID& id) noexcept {
        auto ii = map_.find(id);
        return ii != map_.end() ? &ii->second : nullptr;
    }
    const V* find(const BlockID& id) const noexcept {
        auto ii = map_.find(id);
        return ii != map_.end() ? &ii->second : nullptr;
    }
    V& operator[](const BlockID& id) { return map_[id]; }
    void erase(const BlockID& id) noexcept { map_.erase(id); }
    bool empty() const noexcept { return map_.empty(); }
    size_t size() const noexcept { return map_.size(); }
    void clear() noexcept { map_ = {}; }
};

template <typename V>
class PerBlock<CowBlockID<UID64>, V> {
    using BlockID = CowBlockID<UID64>;

    static constexpr size_t PAGE_BITS = 7;
    static constexpr size_t PAGE_SIZE = size_t{1} << PAGE_BITS;
    static constexpr uint64_t PAGE_MASK = PAGE_SIZE - 1;
    static constexpr size_t NODE_BITS = 9;
    static constexpr size_t NODE_SIZE = size_t{1} << NODE_BITS;
    static constexpr uint64_t NODE_MASK = NODE_SIZE - 1;

    struct Entry {
        // The block's ID; zero: none.
        uint64_t id{};
        V value{};
    };

    struct Node {
        std::unique_ptr<Entry[]> pages[NODE_SIZE];
    };

    // What clear() leaves for the next writer: up to 256 pages, some 1.5 MB,
    // wiped entry by entry when few were made.
    static constexpr size_t KEPT_PAGES = 256;
    static constexpr size_t MAX_TOUCHED = 1024;

    std::vector<std::unique_ptr<Node>> nodes_;
    size_t size_{};
    size_t pages_{};
    // The positions of the entries made since clear(), the first MAX_TOUCHED.
    std::vector<uint64_t> touched_;

    static uint64_t raw(const BlockID& id) noexcept { return id.value().atoms()[0]; }
    static uint64_t position(const BlockID& id) noexcept { return id.value().value(); }

    Entry* slot(const BlockID& id) const noexcept
    {
        const uint64_t pos = position(id);
        const uint64_t page = pos >> PAGE_BITS;
        const uint64_t node = page >> NODE_BITS;
        if (node >= nodes_.size() || !nodes_[node]) {
            return nullptr;
        }
        Entry* entries = nodes_[node]->pages[page & NODE_MASK].get();
        return entries ? entries + (pos & PAGE_MASK) : nullptr;
    }

public:
    V* find(const BlockID& id) noexcept
    {
        Entry* e = slot(id);
        return e && e->id == raw(id) && e->id ? &e->value : nullptr;
    }

    const V* find(const BlockID& id) const noexcept
    {
        const Entry* e = slot(id);
        return e && e->id == raw(id) && e->id ? &e->value : nullptr;
    }

    V& operator[](const BlockID& id)
    {
        const uint64_t pos = position(id);
        const uint64_t page = pos >> PAGE_BITS;
        const uint64_t node = page >> NODE_BITS;
        if (node >= nodes_.size()) {
            nodes_.resize(node + 1);
        }
        if (!nodes_[node]) {
            nodes_[node] = std::make_unique<Node>();
        }
        auto& entries = nodes_[node]->pages[page & NODE_MASK];
        if (!entries) {
            entries = std::make_unique<Entry[]>(PAGE_SIZE);
            pages_++;
        }
        Entry& e = entries[pos & PAGE_MASK];
        if (e.id != raw(id)) {
            if (!e.id) {
                if (touched_.size() < MAX_TOUCHED) {
                    touched_.push_back(pos);
                }
                size_++;
            }
            e.id = raw(id);
            e.value = V{};
        }
        return e.value;
    }

    void erase(const BlockID& id) noexcept
    {
        Entry* e = slot(id);
        if (e && e->id && e->id == raw(id)) {
            *e = Entry{};
            size_--;
        }
    }

    // Live and stale entries: a stale one (a dead block's, overwritten
    // later) counts until it is.
    bool empty() const noexcept { return size_ == 0; }
    size_t size() const noexcept { return size_; }

    void clear() noexcept
    {
        if (touched_.size() < MAX_TOUCHED && pages_ <= KEPT_PAGES) {
            for (uint64_t pos: touched_) {
                const uint64_t page = pos >> PAGE_BITS;
                nodes_[page >> NODE_BITS]->pages[page & NODE_MASK][pos & PAGE_MASK] = Entry{};
            }
        }
        else {
            nodes_.clear();
            nodes_.shrink_to_fit();
            pages_ = 0;
        }
        touched_.clear();
        size_ = 0;
    }
};

}
