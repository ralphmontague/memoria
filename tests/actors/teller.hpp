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

#include <memoria/actors/body.hpp>
#include <memoria/circuit/packed.hpp>

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace memoria::test {

// Shard::Settings::queue_bytes for the tests that go by chance: no list, one that is too long after each turn, now and then, never.
inline uint64_t list_size(uint64_t n) { return (const uint64_t[]){0, 1, 300, 5000, 64 << 20}[n]; }

// Tells the outside of each entry that it takes, so that what goes out is the order in which all of them were.
struct Teller final: actors::Body {
    // What a test may do to the bodies of a shard: a step or a load that does not succeed, for reasons of the machine's. With it some of them ask
    // to hear when the shard is opened.
    struct Machine {
        std::function<Expected<void>(uint64_t actor, const actors::Entry&)> step;
        std::function<Expected<void>(uint64_t actor)> load;
        std::function<bool(const actors::Entry&)> wrong;        // it says something else than on other servers
    };
    const std::vector<uint64_t>& all;
    const uint64_t self;
    std::string type;
    uint64_t hash{1};
    std::optional<int64_t> alarm;
    const Machine* machine{};

    Teller(const std::vector<uint64_t>& a, uint64_t n, std::string_view t, const Machine* m = nullptr): all(a), self(n), type(t), machine(m) {}

    Expected<bool> open(circuit::Shelf& shelf) override
    {
        if (machine && machine->load) { LOGOS_TRY_VOID(machine->load(self)); }
        bool there = false;
        LOGOS_TRY_VOID(shelf.each(0, 1, [&](int64_t, std::span<const uint8_t> v) -> Expected<bool> {
            circuit::PackReader r(v);
            hash = r.fixed();
            if (r.byte()) alarm = int64_t(r.fixed());
            return there = true;
        }));
        return there;
    }
    void tell(const actors::Entry& e, std::vector<actors::Message>& out)
    {
        hash = (hash ^ uint64_t(e.time) ^ e.number << 20 ^ uint64_t(e.tick) << 50 ^ uint64_t(e.opened) << 51) * 0x9e3779b97f4a7c15ull + e.bytes.size();
        circuit::PackWriter w;
        w.number(e.number);
        w.fixed(uint64_t(e.time));
        w.fixed(hash);
        w.text(type);
        out.push_back({actors::OUTSIDE, std::move(w.out)});
    }
    Expected<void> take(const actors::Entry& e, std::vector<actors::Message>& out) override
    {
        if (machine && machine->step) { LOGOS_TRY_VOID(machine->step(self, e)); }
        tell(e, out);
        if (machine && machine->wrong && machine->wrong(e)) out.back().bytes.back() ^= 1;
        if (e.opened) return {};
        if (e.tick) {
            if (alarm && *alarm <= e.time) alarm.reset();
            return {};
        }
        circuit::PackReader r(e.bytes);
        const uint64_t hops = r.number(), is = r.number();
        if (is == 0) {
            alarm.reset();
            return make_error(ErrorCode::INVALID_ARGUMENT, "bad {}", hash);
        }
        if (is < 4) alarm = e.time + int64_t(hash >> 40 & 7);
        for (uint64_t h = hops; h; h--) {
            circuit::PackWriter w;
            w.number(h - 1);
            w.number(4 + (hash >> h & 3));
            w.out.resize(w.out.size() + (hash >> 30 & 63));
            out.push_back({hash >> (h + 5) & 3 ? all[(hash >> (h + 9)) % all.size()] : self, std::move(w.out)});
        }
        return {};
    }
    Expected<bool> follow(actors::Body& before, const actors::Entry& e, std::vector<actors::Message>& out) override
    {
        const auto& b = static_cast<const Teller&>(before);
        if ((b.hash ^ e.number) % 5 == 0) return make_error(ErrorCode::INVALID_ARGUMENT, "it stays {}", b.type);
        hash = b.hash;
        alarm = b.alarm;
        tell(e, out);
        return true;
    }
    std::optional<int64_t> wake() const override { return alarm; }
    size_t bytes() const override { return 100; }
    bool asks() const override { return machine && hash % 3 == 0; }
    Expected<void> write(circuit::Shelf& shelf) override
    {
        circuit::PackWriter w;
        w.fixed(hash);
        w.byte(alarm.has_value());
        if (alarm) w.fixed(uint64_t(*alarm));
        return shelf.put(0, w.out);
    }
    void done(bool) noexcept override {}
};

}
