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

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

namespace memoria {

// The blocks an OLTP store's consistency point reaches and the point before
// it does not (docs/oltp-single-flush-design.md, 2). In a header slot, where
// a snapshot's own superblock has the hot roots and the eviction queue's
// tail; and in memory, gathered between two points.
class SWMRNewBlocks {
public:
    static constexpr size_t SIZE = 1424;

    enum class Kind: uint32_t {
        // No list: a point of an older format, or one with more blocks than
        // a list has room for. Its blocks were flushed before its header.
        NONE = 0,
        // The blocks were flushed before the header: one that does not match
        // is damaged.
        FLUSHED = 1,
        // One flush followed them all: the point is whole only if every
        // block matches.
        UNFLUSHED = 2
    };

    struct Entry {
        uint64_t block;     // raw allocation metadata: position and size
        uint64_t seal;      // a node's seal, its low half; a superblock's check word
    };

    static constexpr size_t CAPACITY = (SIZE - 16) / sizeof(Entry);

private:
    Kind kind_;
    uint32_t size_;
    // In memory: the blocks there was no room for since clear().
    uint64_t overflow_;
    Entry entries_[CAPACITY];

public:
    Kind kind() const noexcept { return kind_; }
    void set_kind(Kind kind) noexcept { kind_ = kind; }

    // Loaded data: a size past the room is told by valid().
    bool valid() const noexcept {
        return size_ <= CAPACITY && overflow_ == 0 && uint32_t(kind_) <= uint32_t(Kind::UNFLUSHED);
    }

    std::span<const Entry> entries() const noexcept { return {entries_, size_}; }
    bool overflowed() const noexcept { return overflow_ != 0; }

    void clear() noexcept
    {
        kind_ = Kind::NONE;
        size_ = 0;
        overflow_ = 0;
    }

    // Once there was no room the list stays without use until clear().
    void add(uint64_t block, uint64_t seal) noexcept
    {
        if (size_ < CAPACITY) [[likely]] {
            entries_[size_++] = Entry{block, seal};
        }
        else {
            overflow_++;
        }
    }

    void add(const SWMRNewBlocks& other) noexcept
    {
        overflow_ += other.overflow_;
        for (const Entry& e: other.entries()) {
            add(e.block, e.seal);
        }
    }

    // What the list should have is not known: of no use until clear().
    void lose() noexcept {
        overflow_ = 1;
    }

    // A block of the list, or of none, is no longer reached.
    void remove(uint64_t block) noexcept
    {
        for (uint32_t c = 0; c < size_; c++) {
            if (entries_[c].block == block) {
                entries_[c] = entries_[--size_];
                return;
            }
        }
    }

    // Into a header slot: what is not used is zero, so that a slot's bytes
    // depend on nothing else.
    void store(SWMRNewBlocks& to, Kind kind) const noexcept
    {
        to.kind_ = kind;
        to.size_ = size_;
        to.overflow_ = 0;
        for (size_t c = 0; c < CAPACITY; c++) {
            to.entries_[c] = c < size_ ? entries_[c] : Entry{0, 0};
        }
    }
};

static_assert(sizeof(SWMRNewBlocks) == SWMRNewBlocks::SIZE);
static_assert(std::is_trivially_copyable_v<SWMRNewBlocks>);

}
