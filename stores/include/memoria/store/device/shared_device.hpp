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

// One device for many stores, and one flush for all that wait
// (docs/shared-device-design.md). Each part is a BlockDevice with the laws of
// one, for one store and its thread; a barrier of a part ends when a flush of
// the whole device has ended that began after the call, and one flush serves
// all parts that wait for it.

#pragma once

#include <memoria/store/device/block_device.hpp>

#include <cstdint>
#include <memory>

namespace memoria::store {

class SharedDevice: public std::enable_shared_from_this<SharedDevice> {
public:
    // A part's place: parts lie in turns, a chunk of each in a row.
    static constexpr uint64_t FIRST = 1 << 20;          // before the first row: the header
    static constexpr uint64_t CHUNK = 16 << 20;
    static constexpr uint64_t MAX_PARTS = 1 << 16;

    // A new one over `base`, whose bytes are taken over. It is no device to
    // open until seal(): when all parts hold what they begin with. Transfers of
    // many threads reach `base` at once, with an allocate() among them.
    static Expected<std::shared_ptr<SharedDevice>> make(BlockDevicePtr base, uint64_t parts, uint64_t chunk = CHUNK);
    Expected<void> seal();

    // NOT_FOUND: there is none, or its making was cut before seal().
    static Expected<std::shared_ptr<SharedDevice>> open(BlockDevicePtr base);
    ~SharedDevice() noexcept;

    uint64_t parts() const noexcept;

    // A part, from any thread, one device of each at a time; it keeps this alive.
    // Of a new device: `size` bytes, zeros.
    Expected<BlockDevicePtr> make_part(uint64_t index, uint64_t size);
    // Of one that was opened. It may be larger than the part was: what is past
    // it has not been written. As with a partition, the store knows its size.
    BlockDevicePtr part(uint64_t index);

    struct Stats {
        uint64_t barriers{};        // asked for by parts
        uint64_t flushes{};         // made for them
        uint64_t held{};            // of these, waited until others had written
    };
    Stats stats() const noexcept;

private:
    struct Impl;
    class Part;
    explicit SharedDevice(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

}
