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

// The last consistency point of an OLTP store on a device that nobody has
// open: how its header says that it was written, and the blocks that it
// brought. For tests that damage a store as a crash or a disk does
// (docs/oltp-single-flush-design.md).

#include <memoria/profiles/impl/cow_lite_profile.hpp>
#include <memoria/store/device/block_device.hpp>
#include <memoria/store/swmr/common/superblock.hpp>

#include <stdexcept>
#include <vector>

namespace memoria::tests {

class LastPoint {
    using Superblock = SWMRSuperblock<CowLiteProfile>;
    using Alc        = AllocationMetadata<CoreApiProfile>;
    static constexpr uint64_t BLOCK = 4096;

    store::BlockDevice& device_;
    std::vector<SWMRNewBlocks::Entry> list_;

    template <typename T>
    static T must(Expected<T> v)
    {
        if (!v) throw std::runtime_error(std::string(v.error().message()));
        if constexpr (!std::is_void_v<T>) return std::move(*v);
    }

public:
    using Kind = SWMRNewBlocks::Kind;

    Kind kind{Kind::NONE};
    uint64_t number{};
    int slot{-1};

    explicit LastPoint(store::BlockDevice& device): device_(device)
    {
        store::AlignedBuffer bytes(2 * BLOCK);
        must(device.read(0, bytes.span()));
        const auto at = [&](int n) { return ptr_cast<const Superblock>(bytes.data() + n * BLOCK); };
        for (int n = 0; n < 2; n++) {
            if (at(n)->match_magick() && at(n)->match_profile_hash() && Superblock::sealed(bytes.span().subspan(n * BLOCK, BLOCK)) &&
                (slot < 0 || at(n)->consistency_point_sequence_id() > number)) {
                slot = n;
                number = at(n)->consistency_point_sequence_id();
            }
        }
        if (slot < 0) {
            throw std::runtime_error("no header slot is one of an OLTP store");
        }
        if (const auto* const blocks = at(slot)->new_blocks()) {
            kind = blocks->kind();
            list_.assign(blocks->entries().begin(), blocks->entries().end());
        }
    }

    size_t size() const noexcept { return list_.size(); }

    // A byte of the block changes.
    void damage(size_t block)
    {
        flip(uint64_t(Alc::from_raw(list_.at(block).block).position()) * BLOCK);
    }
    void damage_all() { for (size_t i = 0; i < size(); i++) damage(i); }
    // The header slot is no longer one: an open takes the other one and tells of it, however the point was written.
    void damage_header() { flip(uint64_t(slot) * BLOCK); }

private:
    void flip(uint64_t pos)
    {
        store::AlignedBuffer bytes(BLOCK);
        must(device_.read(pos, bytes.span()));
        bytes.data()[200] ^= 0xFF;
        must(device_.write(pos, bytes.span()));
        must(device_.barrier());
    }
};

}
