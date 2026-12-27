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

// Containers for what there is by the million and is seldom read (docs/datalog-memory-design.md, 12): no node for an element, and little room to
// spare. An iterator, and a reference to an element, is good till the next change. Two may stand on others: OverIds and OverFlat.

#pragma once

#include <memoria/ee/over.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <ranges>
#include <type_traits>
#include <utility>
#include <vector>

namespace memoria::ee {

// Numbers in their order. Chunks of 65,536 by the upper bits: two bytes a number, the first eight of a chunk within it, or a bitmap once that is smaller.
class Ids {
    static constexpr size_t BITS = 16, RANGE = size_t(1) << BITS, WORDS = RANGE / 64, FEW = 8;
    static constexpr size_t MOST = WORDS * 8 / sizeof(uint16_t);        // numbers as long as a bitmap

    class Chunk {
    public:
        uint64_t high{};

        explicit Chunk(uint64_t h) noexcept: high(h) {}
        Chunk(const Chunk& of): high(of.high), size_(of.size_), room_(of.room_)
        {
            if (room_ == RANGE) {
                bits_ = new uint64_t[WORDS];
                std::copy_n(of.bits_, WORDS, bits_);
            }
            else if (room_ > FEW) {
                low_ = new uint16_t[room_];
                std::copy_n(of.low_, size_, low_);
            }
            else {
                std::copy_n(of.few_, FEW, few_);
            }
        }
        Chunk(Chunk&& of) noexcept: high(of.high) { take(of); }
        Chunk& operator=(Chunk&& of) noexcept
        {
            if (this != &of) {
                drop();
                high = of.high;
                take(of);
            }
            return *this;
        }
        ~Chunk() { drop(); }

        size_t size() const noexcept { return size_; }
        // The place of the first that is not less, and the place after the last: numbers themselves in a bitmap.
        size_t from(size_t at) const noexcept
        {
            if (room_ != RANGE) {
                const uint16_t* const is = numbers();
                return size_t(std::lower_bound(is, is + size_, at, [](uint16_t a, size_t b) { return a < b; }) - is);
            }
            if (at >= RANGE) {
                return RANGE;
            }
            size_t w = at / 64;
            for (uint64_t is = bits_[w] >> (at % 64) << (at % 64);; is = bits_[w]) {
                if (is) {
                    return w * 64 + size_t(std::countr_zero(is));
                }
                if (++w == WORDS) {
                    return RANGE;
                }
            }
        }
        size_t end() const noexcept { return room_ == RANGE ? RANGE : size_; }
        size_t next(size_t place) const noexcept { return room_ == RANGE ? from(place + 1) : place + 1; }
        uint64_t at(size_t place) const noexcept { return high << BITS | (room_ == RANGE ? place : numbers()[place]); }

        bool contains(size_t n) const noexcept
        {
            if (room_ == RANGE) {
                return bits_[n / 64] >> (n % 64) & 1;
            }
            const size_t place = from(n);
            return place < size_ && numbers()[place] == n;
        }
        // One that is not there.
        void insert(size_t n)
        {
            if (room_ != RANGE && size_ == MOST) {
                uint64_t* const bits = new uint64_t[WORDS]{};
                for (size_t i = 0; i < size_; i++) {
                    bits[low_[i] / 64] |= uint64_t(1) << low_[i] % 64;
                }
                drop();
                bits_ = bits;
                room_ = RANGE;
            }
            if (room_ == RANGE) {
                bits_[n / 64] |= uint64_t(1) << n % 64;
            }
            else {
                const size_t place = from(n);
                if (size_ == room_) {
                    set_room(std::min(MOST, room_ + std::max<size_t>(room_ / 4, FEW)));
                }
                uint16_t* const is = numbers();
                std::copy_backward(is + place, is + size_, is + size_ + 1);
                is[place] = uint16_t(n);
            }
            size_++;
        }
        // One that is there.
        void erase(size_t n)
        {
            if (room_ != RANGE) {
                uint16_t* const is = numbers();
                std::copy(is + from(n) + 1, is + size_, is + from(n));
                size_--;
                return;
            }
            bits_[n / 64] &= ~(uint64_t(1) << n % 64);
            if (--size_ <= MOST / 2) {          // not at once, or one that goes and comes would make it again each time
                uint16_t* const low = new uint16_t[MOST / 2];
                size_t i = 0;
                for (size_t p = from(0); p < RANGE; p = from(p + 1)) {
                    low[i++] = uint16_t(p);
                }
                drop();
                low_ = low;
                room_ = MOST / 2;
            }
        }

    private:
        uint32_t size_{};
        uint32_t room_ = FEW;                   // FEW: within; RANGE: a bitmap
        union {
            uint16_t few_[FEW]{};
            uint16_t* low_;
            uint64_t* bits_;
        };

        const uint16_t* numbers() const noexcept { return room_ == FEW ? few_ : low_; }
        uint16_t* numbers() noexcept { return room_ == FEW ? few_ : low_; }
        void set_room(size_t n)
        {
            uint16_t* const low = new uint16_t[n];
            std::copy_n(numbers(), size_, low);
            drop();
            low_ = low;
            room_ = uint32_t(n);
        }
        // What it had; its members are to be set after.
        void drop() noexcept
        {
            if (room_ == RANGE) {
                delete[] bits_;
            }
            else if (room_ > FEW) {
                delete[] low_;
            }
        }
        void take(Chunk& of) noexcept
        {
            size_ = std::exchange(of.size_, 0);
            room_ = std::exchange(of.room_, uint32_t(FEW));
            if (room_ == RANGE) {
                bits_ = of.bits_;
            }
            else if (room_ > FEW) {
                low_ = of.low_;
            }
            else {
                std::copy_n(of.few_, FEW, few_);
            }
        }
    };

public:
    Ids() = default;
    Ids(const Ids&) = default;
    Ids& operator=(const Ids& of) { return *this = Ids(of); }
    Ids(Ids&& of) noexcept: chunks_(std::exchange(of.chunks_, {})), size_(std::exchange(of.size_, 0)) {}
    Ids& operator=(Ids&& of) noexcept
    {
        chunks_ = std::exchange(of.chunks_, {});
        size_ = std::exchange(of.size_, 0);
        return *this;
    }

    size_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }
    void clear() noexcept
    {
        std::vector<Chunk>().swap(chunks_);
        size_ = 0;
    }

    bool contains(uint64_t n) const noexcept
    {
        const size_t c = chunk(n >> BITS);
        return c < chunks_.size() && chunks_[c].high == n >> BITS && chunks_[c].contains(n % RANGE);
    }
    // Whether it was not there.
    bool insert(uint64_t n)
    {
        const size_t c = chunk(n >> BITS);
        if (c == chunks_.size() || chunks_[c].high != n >> BITS) {
            if (chunks_.size() == chunks_.capacity()) {
                chunks_.reserve(chunks_.size() + chunks_.size() / 4 + 1);
            }
            chunks_.insert(chunks_.begin() + ptrdiff_t(c), Chunk(n >> BITS));
        }
        else if (chunks_[c].contains(n % RANGE)) {
            return false;
        }
        chunks_[c].insert(n % RANGE);
        size_++;
        return true;
    }
    // Whether it was there.
    bool erase(uint64_t n)
    {
        const size_t c = chunk(n >> BITS);
        if (c == chunks_.size() || chunks_[c].high != n >> BITS || !chunks_[c].contains(n % RANGE)) {
            return false;
        }
        chunks_[c].erase(n % RANGE);
        if (chunks_[c].size() == 0) {
            chunks_.erase(chunks_.begin() + ptrdiff_t(c));
        }
        size_--;
        return true;
    }

    class const_iterator {
    public:
        using value_type = uint64_t;
        using difference_type = ptrdiff_t;
        using reference = uint64_t;
        using pointer = void;
        using iterator_category = std::input_iterator_tag;
        using iterator_concept = std::forward_iterator_tag;

        const_iterator() = default;
        uint64_t operator*() const noexcept { return of_->chunks_[chunk_].at(place_); }
        const_iterator& operator++() noexcept
        {
            place_ = of_->chunks_[chunk_].next(place_);
            settle();
            return *this;
        }
        const_iterator operator++(int) noexcept { auto was = *this; ++*this; return was; }
        friend bool operator==(const const_iterator& a, const const_iterator& b) noexcept { return a.chunk_ == b.chunk_ && a.place_ == b.place_; }

    private:
        friend class Ids;
        const Ids* of_{};
        size_t chunk_{}, place_{};
        const_iterator(const Ids* of, size_t chunk, size_t place) noexcept: of_(of), chunk_(chunk), place_(place) { settle(); }
        void settle() noexcept
        {
            if (chunk_ < of_->chunks_.size() && place_ >= of_->chunks_[chunk_].end()) {
                chunk_++;
                place_ = chunk_ < of_->chunks_.size() ? of_->chunks_[chunk_].from(0) : 0;
            }
        }
    };
    const_iterator begin() const noexcept { return lower_bound(0); }
    const_iterator end() const noexcept { return {this, chunks_.size(), 0}; }
    const_iterator lower_bound(uint64_t n) const noexcept
    {
        const size_t c = chunk(n >> BITS);
        return {this, c, c == chunks_.size() ? 0 : chunks_[c].high == n >> BITS ? chunks_[c].from(n % RANGE) : chunks_[c].from(0)};
    }

private:
    std::vector<Chunk> chunks_;                 // in the order of `high`, none empty
    size_t size_{};

    // The first that is not less.
    size_t chunk(uint64_t high) const noexcept
    {
        if (chunks_.empty() || chunks_.back().high < high) {
            return chunks_.size();
        }
        return size_t(std::ranges::lower_bound(chunks_, high, {}, &Chunk::high) - chunks_.begin());
    }
};

// Numbers in their order, that may stand on another's.
class OverIds {
public:
    using key_type = uint64_t;
    using value_type = uint64_t;

    // `base` stands on nothing itself.
    static OverIds on(const OverIds& base)
    {
        assert(!base.base_);
        OverIds s;
        s.base_ = base.own_.empty() ? nullptr : &base.own_;
        return s;
    }

    size_t size() const noexcept { return own_.size() + (base_ ? base_->size() - gone_.size() : 0); }
    bool empty() const noexcept { return size() == 0; }
    bool contains(uint64_t n) const noexcept { return own_.contains(n) || (base_ && base_->contains(n) && !gone_.contains(n)); }
    // Whether it was not there.
    bool insert(uint64_t n)
    {
        if (base_ && base_->contains(n)) {
            return gone_.erase(n);
        }
        return own_.insert(n);
    }
    // Whether it was there.
    bool erase(uint64_t n)
    {
        if (base_ && base_->contains(n)) {
            return gone_.insert(n);
        }
        return own_.erase(n);
    }
    // All of it, the base's too.
    void clear() noexcept
    {
        base_ = nullptr;
        own_.clear();
        gone_.clear();
    }
    // Those that are not the base's, and those of the base's that are gone.
    const Ids& own() const noexcept { return own_; }
    const Ids& gone() const noexcept { return gone_; }

    class const_iterator {
    public:
        using value_type = uint64_t;
        using difference_type = ptrdiff_t;
        using reference = uint64_t;
        using pointer = void;
        using iterator_category = std::input_iterator_tag;
        using iterator_concept = std::forward_iterator_tag;

        const_iterator() = default;
        uint64_t operator*() const noexcept { return mine() ? *own_ : *below_; }
        const_iterator& operator++() noexcept
        {
            if (mine()) {
                ++own_;
            }
            else {
                ++below_;
                pass();
            }
            return *this;
        }
        const_iterator operator++(int) noexcept { auto was = *this; ++*this; return was; }
        friend bool operator==(const const_iterator& a, const const_iterator& b) noexcept { return a.own_ == b.own_ && a.below_ == b.below_; }

    private:
        friend class OverIds;
        const OverIds* of_{};
        Ids::const_iterator own_{}, below_{};
        const_iterator(const OverIds* of, Ids::const_iterator own, Ids::const_iterator below) noexcept: of_(of), own_(own), below_(below) { pass(); }
        bool mine() const noexcept
        {
            return !of_->base_ || below_ == of_->base_->end() || (own_ != of_->own_.end() && *own_ < *below_);
        }
        void pass() noexcept
        {
            if (of_->base_ && !of_->gone_.empty()) {
                while (below_ != of_->base_->end() && of_->gone_.contains(*below_)) {
                    ++below_;
                }
            }
        }
    };
    using iterator = const_iterator;
    const_iterator begin() const noexcept { return {this, own_.begin(), base_ ? base_->begin() : Ids::const_iterator{}}; }
    const_iterator end() const noexcept { return {this, own_.end(), base_ ? base_->end() : Ids::const_iterator{}}; }
    const_iterator lower_bound(uint64_t n) const noexcept { return {this, own_.lower_bound(n), base_ ? base_->lower_bound(n) : Ids::const_iterator{}}; }

private:
    const Ids* base_{};
    Ids own_, gone_;
};

// A few plain things that do not change: within, if there are no more than FEW.
template <typename T, size_t FEW>
    requires std::is_trivially_copyable_v<T>
class Few {
public:
    Few() = default;
    template <std::ranges::sized_range R>
    explicit Few(const R& of): size_(uint32_t(std::ranges::size(of)))
    {
        std::ranges::copy(of, make());
    }
    Few(const Few& of): size_(of.size_) { std::copy_n(of.begin(), size_, make()); }
    Few(Few&& of) noexcept: size_(std::exchange(of.size_, 0)), few_(of.few_) {}
    Few& operator=(Few of) noexcept
    {
        std::swap(size_, of.size_);
        std::swap(few_, of.few_);
        return *this;
    }
    ~Few()
    {
        if (size_ > FEW) {
            delete[] many();
        }
    }

    size_t size() const noexcept { return size_; }
    const T* begin() const noexcept { return size_ > FEW ? many() : reinterpret_cast<const T*>(few_.data()); }
    const T* end() const noexcept { return begin() + size_; }

private:
    // Elements, or a pointer to them, at any alignment that both have.
    static constexpr size_t BYTES = std::max(FEW * sizeof(T), sizeof(T*));
    uint32_t size_{};
    alignas(T) std::array<std::byte, BYTES> few_{};

    T* many() const noexcept
    {
        T* p;
        std::memcpy(&p, few_.data(), sizeof(p));
        return p;
    }
    T* make()
    {
        if (size_ <= FEW) {
            return reinterpret_cast<T*>(few_.data());
        }
        T* const p = new T[size_];
        std::memcpy(few_.data(), &p, sizeof(p));
        return p;
    }
};

// A hash map with its elements in one array, for a number and what is small and plain. Between half and four fifths of the places are taken. The greatest
// number is no key.
template <typename V>
class FlatMap {
    static constexpr uint64_t NONE = ~uint64_t(0);

public:
    using key_type = uint64_t;
    using mapped_type = V;
    using value_type = std::pair<uint64_t, V>;
    using hasher = std::hash<uint64_t>;
    using key_equal = std::equal_to<uint64_t>;

    template <typename T>
    class Iterator {
    public:
        using value_type = FlatMap::value_type;
        using difference_type = ptrdiff_t;
        using reference = T&;
        using pointer = T*;
        using iterator_category = std::forward_iterator_tag;

        Iterator() = default;
        Iterator(T* at, T* end) noexcept: at_(at), end_(end) { pass(); }
        template <typename U> requires (std::is_const_v<T> && std::is_same_v<const U, T>)
        Iterator(const Iterator<U>& of) noexcept: at_(of.at_), end_(of.end_) {}
        T& operator*() const noexcept { return *at_; }
        T* operator->() const noexcept { return at_; }
        Iterator& operator++() noexcept { ++at_; pass(); return *this; }
        Iterator operator++(int) noexcept { auto was = *this; ++*this; return was; }
        friend bool operator==(const Iterator& a, const Iterator& b) noexcept { return a.at_ == b.at_; }

    private:
        friend class FlatMap;
        template <typename> friend class Iterator;
        T* at_{};
        T* end_{};
        void pass() noexcept
        {
            while (at_ != end_ && at_->first == NONE) {
                ++at_;
            }
        }
    };
    using iterator = Iterator<value_type>;
    using const_iterator = Iterator<const value_type>;

    size_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }
    void clear() noexcept
    {
        std::vector<value_type>().swap(at_);
        size_ = 0;
    }
    iterator begin() noexcept { return {at_.data(), at_.data() + at_.size()}; }
    iterator end() noexcept { return {at_.data() + at_.size(), at_.data() + at_.size()}; }
    const_iterator begin() const noexcept { return {at_.data(), at_.data() + at_.size()}; }
    const_iterator end() const noexcept { return {at_.data() + at_.size(), at_.data() + at_.size()}; }
    const_iterator cend() const noexcept { return end(); }

    iterator find(uint64_t key) noexcept
    {
        const size_t i = look(key);
        return i == at_.size() ? end() : iterator(at_.data() + i, at_.data() + at_.size());
    }
    const_iterator find(uint64_t key) const noexcept
    {
        const size_t i = look(key);
        return i == at_.size() ? end() : const_iterator(at_.data() + i, at_.data() + at_.size());
    }
    bool contains(uint64_t key) const noexcept { return look(key) != at_.size(); }

    template <typename... A>
    std::pair<iterator, bool> try_emplace(uint64_t key, A&&... a)
    {
        assert(key != NONE);
        if (const size_t i = look(key); i != at_.size()) {
            return {iterator(at_.data() + i, at_.data() + at_.size()), false};
        }
        if ((size_ + 1) * 5 > at_.size() * 4) {
            grow();
        }
        size_t i = home(key);
        while (at_[i].first != NONE) {
            i = i + 1 == at_.size() ? 0 : i + 1;
        }
        at_[i].first = key;
        at_[i].second = V(std::forward<A>(a)...);
        size_++;
        return {iterator(at_.data() + i, at_.data() + at_.size()), true};
    }
    template <typename X>
    std::pair<iterator, bool> emplace(uint64_t key, X&& v) { return try_emplace(key, std::forward<X>(v)); }

    void erase(iterator it) noexcept
    {
        size_t hole = size_t(it.at_ - at_.data());
        const size_t n = at_.size();
        for (size_t i = hole + 1 == n ? 0 : hole + 1; at_[i].first != NONE; i = i + 1 == n ? 0 : i + 1) {
            // One may go back to its home, not before it.
            const size_t h = home(at_[i].first), there = i >= h ? i - h : i + n - h, back = i >= hole ? i - hole : i + n - hole;
            if (there >= back) {
                at_[hole] = std::move(at_[i]);
                hole = i;
            }
        }
        at_[hole] = value_type{NONE, V{}};
        size_--;
    }

private:
    std::vector<value_type> at_;
    size_t size_{};

    size_t home(uint64_t key) const noexcept
    {
        uint64_t h = key * 0x9E3779B97F4A7C15;
        h ^= h >> 32;
        h *= 0xD6E8FEB86659FD93;
        return size_t((unsigned __int128)h * at_.size() >> 64);
    }
    // Its place; none: the size.
    size_t look(uint64_t key) const noexcept
    {
        if (size_ == 0) {
            return at_.size();
        }
        for (size_t i = home(key); at_[i].first != NONE; i = i + 1 == at_.size() ? 0 : i + 1) {
            if (at_[i].first == key) {
                return i;
            }
        }
        return at_.size();
    }
    void grow()
    {
        std::vector<value_type> was;
        was.reserve(std::max<size_t>(4, at_.size() + at_.size() / 2));
        was.resize(was.capacity(), value_type{NONE, V{}});
        was.swap(at_);
        for (value_type& v: was) {
            if (v.first != NONE) {
                size_t i = home(v.first);
                while (at_[i].first != NONE) {
                    i = i + 1 == at_.size() ? 0 : i + 1;
                }
                at_[i] = std::move(v);
            }
        }
    }
};

template <typename V>
using OverFlat = OverKeyed<FlatMap<V>>;

}
