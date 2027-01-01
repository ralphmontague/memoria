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

// What is done to a shard with a log by its tests, and what others see of it: its disks and their power, a random world, the messages that went out.

#include <memoria/actors/shard.hpp>
#include <memoria/api/entry_log/entry_log_api.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/memoria.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>

#include <memoria/core/error_adapters.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "power_cut_disk.hpp"
#include "teller.hpp"

#include <chrono>
#include <format>
#include <functional>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace memoria;
using namespace memoria::actors;
using circuit::PackReader;
using circuit::PackWriter;
using test::Disk;
using test::Raw;
using test::Teller;
using test::list_size;

constexpr uint64_t MB = 1 << 20;

template <typename T>
T must(Expected<T> v)
{
    if (!v) FAIL(v.error().message());
    if constexpr (!std::is_void_v<T>) return std::move(*v);
}
template <typename T>
std::string message_of(const Expected<T>& v) { return v ? std::string("no error") : std::string(v.error().message()); }

// The disks of a shard's store and of its log, which lose their power together.
struct Power {
    std::unique_ptr<Disk> disks[2];
    uint64_t operations{}, cut_at{};
    int good_reads{}, bad_reads{};      // after so many of the first disk's reads, so many fail
    std::chrono::milliseconds pause{};  // before each read and write of it

    Power() { for (auto& d: disks) d = std::make_unique<Disk>(Raw(4 * MB, 0)); }
    Power(const Power& p) { for (int i = 0; i < 2; i++) disks[i] = std::make_unique<Disk>(*p.disks[i]); }

    bool cut() const { return disks[0]->cut || disks[1]->cut; }
    // What is there when it is back: each write that was not flushed or not, as `kept` says.
    void back(const std::function<bool()>& kept)
    {
        for (auto& d: disks) {
            std::vector<char> k(d->pending.size());
            for (char& c: k) c = kept();
            d = std::make_unique<Disk>(d->after(k));
        }
        cut_at = 0;
    }
};

class Wired final: public store::BlockDevice {
    Power& p_;
    Disk& d_;
    Disk& other_;
    test::DiskDevice on_;

    template <typename Fn>
    Expected<void> op(Fn&& fn)
    {
        if (++p_.operations == p_.cut_at) d_.cut_at = d_.operations + 1;
        auto st = fn();
        other_.cut = other_.cut || d_.cut;
        return st;
    }

    void rest() const { if (&d_ == p_.disks[0].get() && p_.pause.count()) std::this_thread::sleep_for(p_.pause); }

public:
    Wired(Power& p, int i): p_(p), d_(*p.disks[i]), other_(*p.disks[1 - i]), on_(d_) {}

    size_t alignment() const noexcept override { return on_.alignment(); }
    uint64_t size() const noexcept override { return on_.size(); }
    std::string describe() const override { return "disk"; }
    Expected<void> read(uint64_t pos, std::span<uint8_t> out) override
    {
        rest();
        if (p_.bad_reads && &d_ == p_.disks[0].get() && p_.good_reads-- <= 0) {
            p_.bad_reads--;
            return make_error(ErrorCode::IO, "a bad sector");
        }
        return on_.read(pos, out);
    }
    Expected<void> write(uint64_t pos, std::span<const uint8_t> in) override
    {
        rest();
        return op([&] { return on_.write(pos, in); });
    }
    Expected<void> barrier() override { return op([&] { return on_.barrier(); }); }
    Expected<void> grow(uint64_t size) override { return op([&] { return on_.grow(size); }); }
};

Expected<std::unique_ptr<Shard>> open(Power& p, bool fresh, Shard::Settings settings, const Maker& maker)
{
    settings.log = true;
    return Shard::open(std::make_unique<Wired>(p, 0), fresh, settings, maker, std::make_unique<Wired>(p, 1));
}

// Something else in a row of a shard's store, while it is closed. `which`: 1 the actors, 2 the queues, 3 the states.
inline void write_row(store::BlockDevicePtr device, uint64_t which, uint64_t hi, uint64_t lo, std::span<const uint8_t> bytes)
{
    using Values = Multimap<UUID, UTinyInt>;
    const auto store = open_oltp_store(std::move(device), SWMRParams());
    must(store->write([&](auto& txn) {
        txn.set_consistency_point(ConsistencyPoint::YES);
        ApiProfileCtrID<CoreApiProfile> id(1, 0x4d41, 0x4143, which);
        id.set_type(ApiProfileCtrID<CoreApiProfile>::Type::TYPE1);
        find<Values>(txn, id)->upsert(UUID::make(hi, lo), Span<const uint8_t>(bytes.data(), bytes.size()));
    }));
    store->close();
}

// One more record at the end of the shard's list.
inline void write_record(store::BlockDevicePtr device, std::span<const uint8_t> bytes)
{
    const auto store = open_oltp_store(std::move(device), SWMRParams());
    must(store->write([&](auto& txn) -> Expected<void> {
        txn.set_consistency_point(ConsistencyPoint::YES);
        ApiProfileCtrID<CoreApiProfile> id(1, 0x4d41, 0x4151, 1);
        id.set_type(ApiProfileCtrID<CoreApiProfile>::Type::TYPE1);
        LOGOS_TRY_VOID(find<EntryLog>(txn, id)->append(LogRecord{.data = bytes}));
        return {};
    }));
    store->close();
}

struct Flushes {
    explicit Flushes(bool one) { ::setenv("MEMORIA_SWMR_SINGLE_FLUSH", one ? "1" : "0", 1); }
    ~Flushes() { ::unsetenv("MEMORIA_SWMR_SINGLE_FLUSH"); }
};

actors::Bytes note(uint64_t hops, uint64_t is)
{
    PackWriter w;
    w.number(hops);
    w.number(is);
    return std::move(w.out);
}

// All that others may have seen of a shard from the outgoing message after `out` and the refused one after `bad` on.
struct Seen {
    std::map<uint64_t, std::string> out, bad;
    bool operator==(const Seen&) const = default;
};
Seen seen(Shard& s, uint64_t out, uint64_t bad)
{
    Seen l;
    must(s.outgoing(out, [&](const Shard::Out& o) {
        std::string t;
        if (o.to == OUTSIDE && o.from != OUTSIDE) {
            PackReader r(o.bytes);
            const uint64_t entry = r.number(), at = r.fixed(), hash = r.fixed();
            t = std::format("entry {} at {}, {:x} {}", entry, at, hash, r.text());
        }
        l.out[o.number] = std::format("{} to {} `{}` {}", o.from, o.to, o.type, t);
        return true;
    }));
    must(s.refused([&](const Shard::Refused& r) {
        if (r.number > bad) l.bad[r.number] = std::format("{}.{} at {}: {}, {} bytes", r.actor, r.entry, r.time, r.why, r.bytes.size());
        return true;
    }));
    return l;
}

std::string difference(const Seen& x, const Seen& y)
{
    std::string r;
    for (const auto& [name, l, m]: {std::tuple("out", &x.out, &y.out), std::tuple("refused", &x.bad, &y.bad)}) {
        for (const auto& [n, t]: *l) if (!m->contains(n) || m->at(n) != t) r += std::format("{} {}: {} | {}\n", name, n, t, m->contains(n) ? m->at(n) : "-");
        for (const auto& [n, t]: *m) if (!l->contains(n)) r += std::format("{} {}: - | {}\n", name, n, t);
    }
    return r.substr(0, 1500);
}

using CallFn = std::function<std::string(Shard&)>;

// What the world does to a shard in one round.
struct Play {
    std::mt19937_64 dice;
    std::vector<uint64_t> all;
    // Whom actors send to: the first ones, and one of another shard. Always the same.
    std::vector<uint64_t> friends{0, 0, 0, 0, 0, actor_of(5, 200'000)};
    uint64_t out{}, bad{};                                      // taken, and forgotten
    uint64_t version{1}, linked{};
    int64_t now{1};

    explicit Play(uint64_t seed): dice(seed) {}
    uint64_t pick(uint64_t n) { return dice() % n; }

    void make(std::vector<CallFn>& calls, uint64_t v)
    {
        const size_t at = all.size();
        all.push_back(OUTSIDE);
        calls.push_back([this, at, v](Shard& s) {
            all[at] = must(s.make(std::format("t@{}", v)));
            if (at < 5) friends[at] = all[at];
            return std::to_string(all[at]);
        });
    }
    std::vector<CallFn> round()
    {
        std::vector<CallFn> calls;
        now += int64_t(pick(4));
        if (out && pick(3) == 0) calls.push_back([n = out - pick(2)](Shard& s) { s.taken(n); return ""; });
        if (bad && pick(3) == 0) calls.push_back([n = bad - pick(2)](Shard& s) { s.forget_refused(n); return ""; });
        for (uint64_t n = pick(8); n; n--) {
            const uint64_t to = all[pick(all.size())];
            switch (pick(20)) {
            case 0: {
                const std::string type = std::format("t@{}", ++version);
                calls.push_back([type](Shard& s) { s.follow(type); return ""; });
                break;
            }
            case 1:
                make(calls, 1 + pick(version));
                break;
            case 2:
                calls.push_back([to](Shard& s) { return message_of(s.unmake(to)); });
                break;
            case 3:
                calls.push_back([](Shard& s) { return std::to_string(s.forward(77, {1, 2}, "t@1")); });
                break;
            case 4:
                calls.push_back([now = now](Shard& s) { s.lose(5, now, "lost", {}); return ""; });
                break;
            case 5: {
                // From another shard: once more, or a new one, for an actor that is there or is to be made or can't be.
                const uint64_t number = linked + pick(2), is = pick(3);
                linked = number;
                const auto bytes = note(pick(3), 1 + pick(11));
                calls.push_back([=](Shard& s) {
                    const uint64_t one = is ? s.reserve(2) : to;
                    return std::format("{} {}", one, must(s.receive(3, number, one, bytes, is == 0 ? "" : is == 1 ? "t@1" : "x@1")));
                });
                break;
            }
            case 6:
                calls.push_back([to](Shard& s) { return message_of(s.bring(to)); });
                break;
            default:
                calls.push_back([to, bytes = note(pick(4), pick(12))](Shard& s) { return message_of(s.send(to, bytes)); });
            }
        }
        return calls;
    }
};

}
