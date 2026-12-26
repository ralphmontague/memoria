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

#include <memoria/core/strings/format.hpp>
#include <memoria/core/tools/generic_error.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <type_traits>

namespace memoria {

// The eviction queue of an OLTP store's snapshot, the part in its superblock
// (docs/oltp-eviction-queue-design.md): the newest entries, and what a commit
// has to know of the older ones, which are in the queue's vector.
//
// An entry is a block's raw allocation metadata. The entries of one commit
// are a group behind a marker: S << 4 with OLD or YOUNG in the four bits
// where an entry has its level.
class SWMREvictionTail {
public:
    static constexpr size_t SIZE = 1024;

    // E4: the blocks of one batch in the vector at most, and the words of
    // its header: the marker, `after` (0 in an old batch), the blocks.
    static constexpr uint64_t BATCH = 1024;
    static constexpr uint64_t BATCH_HEADER = 3;

    static constexpr uint64_t MARKER_BITS = 4;
    static constexpr uint64_t MARKER_MASK = (uint64_t{1} << MARKER_BITS) - 1;
    static constexpr uint64_t OLD = 0xF;
    static constexpr uint64_t YOUNG = 0xE;

    static constexpr uint64_t marker(uint64_t sequence, uint64_t kind) noexcept {
        return (sequence << MARKER_BITS) | kind;
    }

    // The blocks commit `sequence` freed. Old: a snapshot before it may reach
    // them. Young: the snapshots between `after` and it (E3).
    struct Group {
        uint64_t sequence;
        uint64_t after;
        bool young;
        std::span<const uint64_t> blocks;
    };

    // The young batches of the vector or the old ones: a queue of its own.
    // The young section is first in the vector.
    struct Section {
        uint64_t words;             // in the vector
        uint64_t blocks;            // the entries
        uint64_t l0;                // their size in 4 KiB blocks
        uint64_t front_sequence;    // the first batch
        uint64_t front_after;
        uint64_t front_blocks;      // 0: no batches

        void add_batch(uint64_t sequence, uint64_t after, uint64_t size) noexcept
        {
            if (blocks == 0) {
                set_front(sequence, after, size);
            }
            words += BATCH_HEADER + size;
            blocks += size;
        }
        // The first batch goes, of `size_l0` 4 KiB blocks: the next one is
        // to be set, if there is one.
        void remove_front(uint64_t size_l0) noexcept
        {
            words -= BATCH_HEADER + front_blocks;
            blocks -= front_blocks;
            l0 -= size_l0;
            set_front(0, 0, 0);
        }
        void set_front(uint64_t sequence, uint64_t after, uint64_t size) noexcept
        {
            front_sequence = sequence;
            front_after = after;
            front_blocks = size;
        }
    };

    static constexpr size_t CAPACITY = (SIZE - 2 * sizeof(Section)) / sizeof(uint64_t) - 2;

private:
    uint64_t size_;             // words_ used
    uint64_t blocks_;           // the entries in words_
    Section young_;
    Section old_;
    uint64_t words_[CAPACITY];

public:
    void reset() noexcept {
        std::memset(static_cast<void*>(this), 0, sizeof(*this));
    }

    // The entries of the queue: here, in the vector, both.
    uint64_t blocks() const noexcept { return blocks_; }
    uint64_t stored() const noexcept { return young_.blocks + old_.blocks; }
    uint64_t stored_l0() const noexcept { return young_.l0 + old_.l0; }
    uint64_t total() const noexcept { return blocks_ + stored(); }

    Section& section(bool young) noexcept { return young ? young_ : old_; }
    const Section& section(bool young) const noexcept { return young ? young_ : old_; }

    // Where a section begins in the vector.
    uint64_t section_start(bool young) const noexcept { return young ? 0 : young_.words; }
    uint64_t stored_words() const noexcept { return young_.words + old_.words; }

    size_t words() const noexcept { return size_; }

    static constexpr size_t words_for(size_t old_blocks, size_t young_blocks) noexcept {
        return (old_blocks ? old_blocks + 1 : 0) + (young_blocks ? young_blocks + 2 : 0);
    }

    // Whether a commit's groups go in.
    bool fits(size_t old_blocks, size_t young_blocks) const noexcept {
        return words_for(old_blocks, young_blocks) <= CAPACITY - size_;
    }

    // `blocks`: allocation metadata. Nothing for no blocks.
    template <typename Blocks>
    void append(uint64_t sequence, const Blocks& blocks)
    {
        check_room(words_for(blocks.size(), 0));
        if (blocks.size() > 0) {
            words_[size_++] = marker(sequence, OLD);
            append_blocks(blocks);
        }
    }

    template <typename Blocks>
    void append_young(uint64_t sequence, uint64_t after, const Blocks& blocks)
    {
        check_room(words_for(0, blocks.size()));
        if (blocks.size() > 0) {
            words_[size_++] = marker(sequence, YOUNG);
            words_[size_++] = after;
            append_blocks(blocks);
        }
    }

    template <typename Fn>
    void for_each(Fn&& fn) const
    {
        for (size_t pos = 0; pos < size_;) {
            Group group;
            pos = read_group(pos, group);
            fn(group);
        }
    }

    // Whether a group here is young: a word that looks as its marker (the
    // first one is, see first_candidate()).
    bool has_young() const noexcept
    {
        return std::any_of(words_, words_ + size_, [](uint64_t word) {
            return (word & MARKER_MASK) == YOUNG;
        });
    }

    // The first group that is young, or old and of a commit up to
    // `old_through`; words() for none. Every commit asks, and a tail has a
    // group or two for each commit since the last consistency point: the
    // words are looked at, not the groups. The first one found is a marker:
    // a block is none, and an `after`, which may look as one, follows a
    // young group's.
    size_t first_candidate(uint64_t old_through) const noexcept
    {
        const uint64_t old_end = marker(old_through, OLD);
        for (size_t c = 0; c < size_; c++) {
            const uint64_t kind = words_[c] & MARKER_MASK;
            if (kind == YOUNG || (kind == OLD && words_[c] <= old_end)) {
                return c;
            }
        }
        return size_;
    }

    // Removes the groups fn(group) is true for: the released, the spilled.
    // `from`: a group's position, the ones before it stay.
    template <typename Fn>
    void remove_if(Fn&& fn, size_t from = 0)
    {
        size_t to = from;
        for (size_t pos = from; pos < size_;)
        {
            Group group;
            const size_t next = read_group(pos, group);
            if (fn(static_cast<const Group&>(group))) {
                blocks_ -= group.blocks.size();
            }
            else {
                if (to != pos) {
                    std::copy(words_ + pos, words_ + next, words_ + to);
                }
                to += next - pos;
            }
            pos = next;
        }
        if (to != size_) {
            std::fill(words_ + to, words_ + size_, 0);
            size_ = to;
        }
    }

    // Loaded data (L5): what is wrong with it, empty if nothing. The other
    // functions take a tail this one passes.
    std::string problem(uint64_t sequence) const
    {
        if (size_ > CAPACITY) {
            return fmt::format("{} words of {}", size_, CAPACITY);
        }
        uint64_t blocks = 0;
        for (size_t pos = 0; pos < size_;)
        {
            const uint64_t kind = words_[pos] & MARKER_MASK;
            const uint64_t seq = words_[pos] >> MARKER_BITS;
            if (kind != OLD && kind != YOUNG) {
                return fmt::format("word {} is not a marker", pos);
            }
            if (seq > sequence) {
                return fmt::format("the entries of commit {} in snapshot {}", seq, sequence);
            }
            if (kind == YOUNG && (pos + 1 >= size_ || words_[pos + 1] >= seq)) {
                return fmt::format("the young entries of commit {} have no consistency point before it", seq);
            }
            const size_t from = pos + (kind == YOUNG ? 2 : 1);
            pos = group_end(from);
            if (pos == from) {
                return fmt::format("no entries of commit {}", seq);
            }
            blocks += pos - from;
        }
        if (blocks != blocks_) {
            return fmt::format("{} entries, its count is {}", blocks, blocks_);
        }
        for (bool young: {true, false})
        {
            const Section& s = section(young);
            if (s.front_blocks > s.blocks || (s.front_blocks == 0) != (s.blocks == 0) || s.l0 < s.blocks ||
                s.front_blocks > BATCH || s.front_sequence > sequence || s.words > MAX_WORDS ||
                (s.blocks == 0) != (s.words == 0) || s.words < s.blocks ||
                (young ? s.blocks > 0 && s.front_after >= s.front_sequence : s.front_after != 0)) {
                return fmt::format("the vector's {} section has {} entries of {} blocks in {} words, "
                                   "its first batch {} of the commits {} to {}",
                                   young ? "young" : "old", s.blocks, s.l0, s.words,
                                   s.front_blocks, s.front_after, s.front_sequence);
            }
        }
        return {};
    }

private:
    // More than a store has blocks: sums of loaded sizes do not wrap.
    static constexpr uint64_t MAX_WORDS = uint64_t{1} << 48;

    void check_room(size_t words) const
    {
        if (MMA_UNLIKELY(words > CAPACITY - size_)) {
            MEMORIA_MAKE_GENERIC_ERROR("The eviction queue's tail has {} words, no room for {}", size_, words).do_throw();
        }
    }

    template <typename Blocks>
    void append_blocks(const Blocks& blocks)
    {
        for (const auto& block: blocks) {
            if constexpr (std::is_convertible_v<decltype(block), uint64_t>) {
                words_[size_++] = block;
            }
            else {
                words_[size_++] = block.raw_data();
            }
        }
        blocks_ += blocks.size();
    }

    size_t group_end(size_t pos) const noexcept
    {
        while (pos < size_ && (words_[pos] & MARKER_MASK) < YOUNG) {
            pos++;
        }
        return pos;
    }

    size_t read_group(size_t pos, Group& group) const noexcept
    {
        group.sequence = words_[pos] >> MARKER_BITS;
        group.young = (words_[pos] & MARKER_MASK) == YOUNG;
        pos++;
        group.after = group.young ? words_[pos++] : 0;
        const size_t end = group_end(pos);
        group.blocks = std::span<const uint64_t>(words_ + pos, end - pos);
        return end;
    }
};

static_assert(sizeof(SWMREvictionTail) == SWMREvictionTail::SIZE);
static_assert(std::is_trivially_copyable_v<SWMREvictionTail>);

}
