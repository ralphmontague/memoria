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

// A disk in memory that loses, at a power cut, any of the writes since its
// last flush, and a device over it.

#include <memoria/store/device/block_device.hpp>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace memoria::test {

using Raw = std::vector<uint8_t>;

// A disk: what is durable, and what it has taken since the last flush. It
// outlives the stores over it.
struct Disk {
    struct Op {
        uint64_t pos{};
        Raw bytes;                // empty: a growth to `pos`
    };
    Raw durable, now;
    std::vector<Op> pending;
    uint64_t operations{}, barriers{}, cut_at{};
    std::vector<uint64_t> flushed_at;       // the numbers of the operations that are flushes
    uint64_t most{UINT64_MAX};      // it does not grow past this
    bool cut{};
    bool torn{};                    // the operation of the cut is a write, `pending`'s last

    explicit Disk(Raw bytes): durable(std::move(bytes)), now(durable) {}

    static void apply(Raw& to, const Op& op, size_t length)
    {
        if (op.bytes.empty()) {
            to.resize(std::max<size_t>(to.size(), op.pos), 0);
        }
        else if (op.pos + op.bytes.size() <= to.size()) {   // else its growth was lost
            std::memcpy(to.data() + op.pos, op.bytes.data(), length);
        }
    }

    // What a power cut leaves, `kept` of the pending operations.
    Raw after(const std::vector<char>& kept) const
    {
        Raw out = durable;
        for (size_t c = 0; c < pending.size(); c++) {
            if (kept[c]) {
                const size_t size = pending[c].bytes.size();
                apply(out, pending[c], torn && c + 1 == pending.size() ? size / 1024 * 512 : size);
            }
        }
        return out;
    }

    // The process died, the disk goes on.
    void go_on() {
        if (torn) {
            Op& last = pending.back();
            last.bytes.resize(last.bytes.size() / 1024 * 512);
            if (last.bytes.empty()) pending.pop_back();
        }
        now = durable;
        for (const Op& op: pending) apply(now, op, op.bytes.size());
        cut = torn = false;
        cut_at = 0;
    }
};

class DiskDevice final: public store::BlockDevice {
    Disk& d_;

    Expected<void> step()
    {
        if (!d_.cut) {
            d_.cut = ++d_.operations == d_.cut_at;
            if (!d_.cut) return {};
        }
        return make_error(ErrorCode::IO, "the power is off");
    }

public:
    explicit DiskDevice(Disk& d): d_(d) {}

    size_t alignment() const noexcept override { return store::DEVICE_ALIGNMENT; }
    uint64_t size() const noexcept override { return d_.now.size(); }
    std::string describe() const override { return "disk"; }

    Expected<void> read(uint64_t pos, std::span<uint8_t> out) override
    {
        if (d_.cut) return make_error(ErrorCode::IO, "the power is off");
        if (pos + out.size() > d_.now.size()) return make_error(ErrorCode::IO, "a read past the end");
        std::memcpy(out.data(), d_.now.data() + pos, out.size());
        return {};
    }
    Expected<void> write(uint64_t pos, std::span<const uint8_t> in) override
    {
        const bool before = d_.cut;
        auto st = step();
        if (before) return st;
        d_.pending.push_back({pos, Raw(in.begin(), in.end())});
        d_.torn = d_.cut;
        if (st) Disk::apply(d_.now, d_.pending.back(), in.size());
        return st;
    }
    Expected<void> barrier() override
    {
        LOGOS_TRY_VOID(step());
        d_.barriers++;
        d_.flushed_at.push_back(d_.operations);
        for (const auto& op: d_.pending) Disk::apply(d_.durable, op, op.bytes.size());
        d_.pending.clear();
        return {};
    }
    Expected<void> grow(uint64_t size) override
    {
        if (size > d_.most) return make_error(ErrorCode::OUT_OF_SPACE, "no room left");
        LOGOS_TRY_VOID(step());
        d_.pending.push_back({size, {}});
        Disk::apply(d_.now, d_.pending.back(), 0);
        return {};
    }
};

}
