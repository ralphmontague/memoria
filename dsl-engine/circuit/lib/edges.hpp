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

// The net's edges, found by what each is (a pattern, the number it begins at, its constants) and by its number, where it goes
// (docs/datalog-memory-design.md, 12). There are two and more for each rule, so they are records in one array with two tables of their places. An
// edge that goes while another has got its number leaves the number to that one. They may stand on another's edges, which stand on nothing.

#pragma once

#include <memoria/ee/packed.hpp>
#include <memoria/flow/batch.hpp>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <vector>

namespace memoria::circuit {

class Edges {
public:
    using Word = flow::Word;

    struct Edge {
        size_t pattern{};
        uint64_t b{}, to{};
        uint64_t rules{};                       // how many go through it
        std::span<const Word> consts;           // till the next change
    };

    static Edges on(const Edges& base)
    {
        assert(!base.base_);
        Edges e;
        e.base_ = base.size() ? &base : nullptr;
        return e;
    }

    size_t size() const noexcept { return own_size() + (base_ ? base_->size() - other_.size() : 0); }
    // Those that are not the base's as they are there.
    size_t own_size() const noexcept { return records_.size() - free_.size(); }

    std::optional<Edge> find(size_t pattern, uint64_t b, std::span<const Word> consts) const noexcept
    {
        const uint32_t hash = hash_of(pattern, b, consts);
        if (const uint32_t i = look(hash, pattern, b, consts); i != NONE) {
            return edge(i);
        }
        const uint32_t below = base_ ? base_->look(hash, pattern, b, consts) : NONE;
        return below != NONE && !other_.contains(below) ? std::optional(base_->edge(below)) : std::nullopt;
    }
    std::optional<Edge> at(uint64_t number) const noexcept
    {
        if (const uint32_t i = look(number); i != NONE) {
            return edge(i);
        }
        const uint32_t below = base_ ? base_->look(number) : NONE;
        return below != NONE && !renamed_.contains(below) ? std::optional(base_->edge(below)) : std::nullopt;
    }
    bool contains(uint64_t number) const noexcept { return at(number).has_value(); }

    // The place of one that is there, to be changed: the base's is laid on. Good till that edge goes.
    std::optional<uint32_t> lay(size_t pattern, uint64_t b, std::span<const Word> consts)
    {
        const uint32_t hash = hash_of(pattern, b, consts);
        if (const uint32_t i = look(hash, pattern, b, consts); i != NONE) {
            return i;
        }
        const uint32_t below = base_ ? base_->look(hash, pattern, b, consts) : NONE;
        if (below == NONE || other_.contains(below)) {
            return {};
        }
        const Record& r = base_->records_[below];
        const bool named = look(r.to) == NONE && !renamed_.contains(below) && base_->look(r.to) == below;
        other_.insert(below);
        return put(hash, pattern, b, consts, r.to, r.rules, named);
    }
    // One that is not there, with no rules yet. Another edge with this number loses it.
    uint32_t add(size_t pattern, uint64_t b, std::span<const Word> consts, uint64_t to)
    {
        assert(!find(pattern, b, consts));
        return put(hash_of(pattern, b, consts), pattern, b, consts, to, 0, true);
    }
    uint64_t number(uint32_t place) const noexcept { return records_[place].to; }
    uint64_t rules(uint32_t place) const noexcept { return records_[place].rules; }
    void set_rules(uint32_t place, uint64_t rules) noexcept { records_[place].rules = rules; }
    // Whether its number is nobody's now.
    bool erase(uint32_t place)
    {
        Record& r = records_[place];
        by_what_.erase(place, r.hash, [&](uint32_t i) { return records_[i].hash; });
        const bool named = look(r.to) == place;
        if (named) {
            by_number_.erase(place, hash_of(r.to), [&](uint32_t i) { return hash_of(records_[i].to); });
        }
        if (r.width) {
            free_consts_[r.width].push_back(r.consts);
        }
        r = {};
        free_.push_back(place);
        return named;
    }

    // Each edge that has a number, in no order: fn(const Edge&).
    template <typename Fn>
    void each(Fn&& fn) const
    {
        each_own(fn);
        if (base_) {
            base_->by_number_.each([&](uint32_t i) {
                if (!renamed_.contains(i)) {
                    fn(base_->edge(i));
                }
            });
        }
    }
    // Of those that are not the base's as they are there.
    template <typename Fn>
    void each_own(Fn&& fn) const
    {
        by_number_.each([&](uint32_t i) { fn(edge(i)); });
    }

private:
    static constexpr uint32_t NONE = ~uint32_t(0);

    struct Record {
        uint64_t b{}, to{}, rules{};
        uint32_t pattern{}, hash{};
        uint32_t consts{}, width{};             // in consts_
    };

    // Places of records by a hash: open addressing, between half and four fifths taken.
    class Table {
    public:
        // The place for which `is` holds; none: NONE.
        template <typename Is>
        uint32_t look(uint32_t hash, Is&& is) const noexcept
        {
            if (size_) {
                for (size_t i = home(hash); at_[i] != NONE; i = next(i)) {
                    if (is(at_[i])) {
                        return at_[i];
                    }
                }
            }
            return NONE;
        }
        template <typename HashOf>
        void insert(uint32_t place, uint32_t hash, HashOf&& hash_of)
        {
            if ((size_ + 1) * 5 > at_.size() * 4) {
                std::vector<uint32_t> was(std::max<size_t>(4, at_.size() + at_.size() / 2), NONE);
                was.swap(at_);
                for (const uint32_t p: was) {
                    if (p != NONE) {
                        put(p, hash_of(p));
                    }
                }
            }
            put(place, hash);
            size_++;
        }
        // One that is there.
        template <typename HashOf>
        void erase(uint32_t place, uint32_t hash, HashOf&& hash_of) noexcept
        {
            size_t hole = home(hash);
            while (at_[hole] != place) {
                assert(at_[hole] != NONE);
                hole = next(hole);
            }
            const size_t n = at_.size();
            for (size_t i = next(hole); at_[i] != NONE; i = next(i)) {
                // One may go back to its home, not before it.
                const size_t h = home(hash_of(at_[i]));
                if ((i >= h ? i - h : i + n - h) >= (i >= hole ? i - hole : i + n - hole)) {
                    at_[hole] = at_[i];
                    hole = i;
                }
            }
            at_[hole] = NONE;
            size_--;
        }
        // Another record in the place of one with the same hash.
        void replace(uint32_t place, uint32_t by, uint32_t hash) noexcept
        {
            size_t i = home(hash);
            while (at_[i] != place) {
                i = next(i);
            }
            at_[i] = by;
        }
        template <typename Fn>
        void each(Fn&& fn) const
        {
            for (const uint32_t p: at_) {
                if (p != NONE) {
                    fn(p);
                }
            }
        }

    private:
        std::vector<uint32_t> at_;
        size_t size_{};

        size_t home(uint32_t hash) const noexcept { return size_t(uint64_t(hash) * at_.size() >> 32); }
        size_t next(size_t i) const noexcept { return i + 1 == at_.size() ? 0 : i + 1; }
        void put(uint32_t place, uint32_t hash) noexcept
        {
            size_t i = home(hash);
            while (at_[i] != NONE) {
                i = next(i);
            }
            at_[i] = place;
        }
    };

    const Edges* base_{};
    std::vector<Record> records_;
    std::vector<uint32_t> free_;                // of them
    std::vector<Word> consts_;
    std::map<uint32_t, std::vector<uint32_t>> free_consts_;     // by how many they are
    Table by_what_, by_number_;
    ee::Ids other_;                             // records of the base's that are another here, or gone
    ee::Ids renamed_;                           // those whose numbers are another's here, or gone

    static uint64_t mix(uint64_t h) noexcept
    {
        h ^= h >> 32;
        h *= 0xD6E8FEB86659FD93;
        h ^= h >> 32;
        return h * 0x9E3779B97F4A7C15;
    }
    static uint32_t hash_of(size_t pattern, uint64_t b, std::span<const Word> consts) noexcept
    {
        uint64_t h = mix(mix(pattern + 1) + b);
        for (const Word w: consts) {
            h = mix(h + w);
        }
        return uint32_t(h >> 32);
    }
    static uint32_t hash_of(uint64_t number) noexcept { return uint32_t(mix(number + 1) >> 32); }

    std::span<const Word> consts_of(const Record& r) const noexcept { return std::span(consts_).subspan(r.consts, r.width); }
    Edge edge(uint32_t i) const noexcept
    {
        const Record& r = records_[i];
        return {r.pattern, r.b, r.to, r.rules, consts_of(r)};
    }
    uint32_t look(uint32_t hash, size_t pattern, uint64_t b, std::span<const Word> consts) const noexcept
    {
        return by_what_.look(hash, [&](uint32_t i) {
            const Record& r = records_[i];
            return r.hash == hash && r.b == b && r.pattern == pattern && std::ranges::equal(consts_of(r), consts);
        });
    }
    uint32_t look(uint64_t number) const noexcept
    {
        return by_number_.look(hash_of(number), [&](uint32_t i) { return records_[i].to == number; });
    }

    uint32_t put(uint32_t hash, size_t pattern, uint64_t b, std::span<const Word> consts, uint64_t to, uint64_t rules, bool named)
    {
        Record r{.b = b, .to = to, .rules = rules, .pattern = uint32_t(pattern), .hash = hash, .width = uint32_t(consts.size())};
        if (r.width) {
            if (const auto f = free_consts_.find(r.width); f != free_consts_.end()) {
                r.consts = f->second.back();
                f->second.pop_back();
                if (f->second.empty()) {
                    free_consts_.erase(f);
                }
                std::ranges::copy(consts, consts_.begin() + ptrdiff_t(r.consts));
            }
            else {
                r.consts = uint32_t(consts_.size());
                if (consts_.capacity() - consts_.size() < consts.size()) {
                    consts_.reserve(consts_.size() + std::max(consts_.size() / 4, 2 * consts.size()));
                }
                consts_.insert(consts_.end(), consts.begin(), consts.end());
            }
        }
        uint32_t place;
        if (!free_.empty()) {
            place = free_.back();
            free_.pop_back();
            records_[place] = r;
        }
        else {
            place = uint32_t(records_.size());
            if (records_.size() == records_.capacity()) {
                records_.reserve(records_.size() + records_.size() / 4 + 2);
            }
            records_.push_back(r);
        }
        by_what_.insert(place, hash, [&](uint32_t i) { return records_[i].hash; });
        if (named) {
            if (const uint32_t other = look(to); other != NONE) {
                by_number_.replace(other, place, hash_of(to));
            }
            else {
                by_number_.insert(place, hash_of(to), [&](uint32_t i) { return hash_of(records_[i].to); });
            }
            if (const uint32_t below = base_ ? base_->look(to) : NONE; below != NONE) {
                renamed_.insert(below);
            }
        }
        return place;
    }
};

}
