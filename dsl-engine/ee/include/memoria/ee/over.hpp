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

// Containers that may stand on another of their kind, which they read and never change
// (docs/datalog-memory-design.md, 5): what is changed, added or erased is their own, so many
// may stand on one, each at the price of what it changed. One that stands on nothing is a std container
// and a comparison.

#pragma once

#include <algorithm>
#include <bit>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace memoria::ee {

// What knows how to stand on another of its kind: `static T on(const T& base)`. The base outlives it and is not changed meanwhile.
template <typename T>
concept Standing = requires(const T& base) { { T::on(base) } -> std::same_as<T>; };

// Another's as one's own: standing on it, or a copy.
template <typename T>
T laid_on(const T& base)
{
    if constexpr (Standing<T>) {
        return T::on(base);
    }
    else {
        return base;
    }
}

// Elements by their numbers: first those of the base, which may be changed here, then its own.
template <typename T>
class OverVector {
public:
    using value_type = T;

    OverVector() = default;
    OverVector(OverVector&&) noexcept = default;
    OverVector& operator=(OverVector&&) noexcept = default;
    OverVector(const OverVector& of) requires std::copy_constructible<T>: base_(of.base_), from_(of.from_), own_(of.own_), changed_(of.changed_)
    {
        slots_.resize(of.slots_.size());
        for (size_t i = 0; i < slots_.size(); i++) {
            slots_[i].at = of.slots_[i].at;
            if (of.slots_[i].is) {
                slots_[i].is = std::make_unique<T>(*of.slots_[i].is);
            }
        }
    }
    OverVector& operator=(const OverVector& of) requires std::copy_constructible<T>
    {
        return *this = OverVector(of);
    }

    // `base` stands on nothing itself.
    static OverVector on(const OverVector& base)
    {
        assert(!base.base_);
        OverVector v;
        v.base_ = &base;
        v.from_ = base.size();
        return v;
    }

    size_t size() const noexcept { return from_ + own_.size(); }
    bool empty() const noexcept { return size() == 0; }
    // How many are the base's.
    size_t below() const noexcept { return from_; }

    const T& operator[](size_t i) const noexcept
    {
        if (i >= from_) [[likely]] {
            return own_[i - from_];
        }
        const T* const mine = changed(i);
        return mine ? *mine : base_->own_[i];
    }
    const T& back() const noexcept { return (*this)[size() - 1]; }

    // To be changed: the base's is laid on first. The reference is good till an element is added.
    T& change(size_t i)
    {
        if (i >= from_) {
            return own_[i - from_];
        }
        if (T* const mine = changed(i)) {
            return *mine;
        }
        if (2 * (changed_ + 1) > slots_.size()) {
            grow();
        }
        Slot& s = slots_[place(i)];
        s.at = i;
        s.is = std::make_unique<T>(laid_on(base_->own_[i]));
        changed_++;
        return *s.is;
    }
    T& change_last() { return change(size() - 1); }

    // The base's as it is, or nothing where it was not changed: whoever knows that there is no difference may say so.
    void forget(size_t i) noexcept
    {
        if (i >= from_ || !changed(i)) {
            return;
        }
        const size_t mask = slots_.size() - 1;
        size_t hole = place(i);
        slots_[hole] = {};
        changed_--;
        for (size_t at = (hole + 1) & mask; slots_[at].is; at = (at + 1) & mask) {
            const size_t home = hash(slots_[at].at);
            if (((at - home) & mask) >= ((at - hole) & mask)) {
                slots_[hole] = std::exchange(slots_[at], {});
                hole = at;
            }
        }
    }

    T& push_back(T v) { return own_.emplace_back(std::move(v)); }
    template <typename... A>
    T& emplace_back(A&&... a) { return own_.emplace_back(std::forward<A>(a)...); }
    // To so many at least, with empty ones.
    void grow_to(size_t n)
    {
        if (n > size()) {
            own_.resize(n - from_);
        }
    }

    // The numbers of those that are not the base's, or not any more, in their order.
    std::vector<size_t> own_numbers() const
    {
        std::vector<size_t> out;
        out.reserve(changed_ + own_.size());
        for (const Slot& s: slots_) {
            if (s.is) {
                out.push_back(s.at);
            }
        }
        std::sort(out.begin(), out.end());
        for (size_t i = 0; i < own_.size(); i++) {
            out.push_back(from_ + i);
        }
        return out;
    }
    // Those that are not the base's, or not any more: fn(i, T&).
    template <typename Fn>
    void each_own(Fn&& fn)
    {
        for (Slot& s: slots_) {
            if (s.is) {
                fn(s.at, *s.is);
            }
        }
        for (size_t i = 0; i < own_.size(); i++) {
            fn(from_ + i, own_[i]);
        }
    }
    template <typename Fn>
    void each_own(Fn&& fn) const
    {
        for (const Slot& s: slots_) {
            if (s.is) {
                fn(s.at, std::as_const(*s.is));
            }
        }
        for (size_t i = 0; i < own_.size(); i++) {
            fn(from_ + i, own_[i]);
        }
    }

    class const_iterator {
    public:
        using value_type = T;
        using difference_type = ptrdiff_t;
        using reference = const T&;
        using pointer = const T*;
        using iterator_category = std::random_access_iterator_tag;

        const_iterator() = default;
        const_iterator(const OverVector* of, size_t at): of_(of), at_(at) {}
        const T& operator*() const { return (*of_)[at_]; }
        const T* operator->() const { return &(*of_)[at_]; }
        const T& operator[](ptrdiff_t n) const { return (*of_)[at_ + size_t(n)]; }
        const_iterator& operator++() { ++at_; return *this; }
        const_iterator operator++(int) { auto was = *this; ++at_; return was; }
        const_iterator& operator--() { --at_; return *this; }
        const_iterator operator--(int) { auto was = *this; --at_; return was; }
        const_iterator& operator+=(ptrdiff_t n) { at_ += size_t(n); return *this; }
        const_iterator& operator-=(ptrdiff_t n) { at_ -= size_t(n); return *this; }
        friend const_iterator operator+(const_iterator i, ptrdiff_t n) { return i += n; }
        friend const_iterator operator+(ptrdiff_t n, const_iterator i) { return i += n; }
        friend const_iterator operator-(const_iterator i, ptrdiff_t n) { return i -= n; }
        friend ptrdiff_t operator-(const const_iterator& a, const const_iterator& b) { return ptrdiff_t(a.at_) - ptrdiff_t(b.at_); }
        friend bool operator==(const const_iterator& a, const const_iterator& b) { return a.at_ == b.at_; }
        friend auto operator<=>(const const_iterator& a, const const_iterator& b) { return a.at_ <=> b.at_; }

    private:
        const OverVector* of_{};
        size_t at_{};
    };
    using iterator = const_iterator;
    const_iterator begin() const noexcept { return {this, 0}; }
    const_iterator end() const noexcept { return {this, size()}; }

private:
    struct Slot {
        size_t at{};
        std::unique_ptr<T> is{};
    };

    const OverVector* base_{};
    size_t from_{};
    std::vector<T> own_;
    std::vector<Slot> slots_;           // of the base's, those changed: open addressing, a power of two, at most half full
    size_t changed_{};

    size_t hash(size_t i) const noexcept { return (i * 0x9E3779B97F4A7C15) >> (64 - std::countr_zero(slots_.size())); }
    // Where it is, or the free slot it would take.
    size_t place(size_t i) const noexcept
    {
        size_t at = hash(i);
        while (slots_[at].is && slots_[at].at != i) {
            at = (at + 1) & (slots_.size() - 1);
        }
        return at;
    }
    T* changed(size_t i) const noexcept { return changed_ ? slots_[place(i)].is.get() : nullptr; }
    void grow()
    {
        std::vector<Slot> was = std::exchange(slots_, std::vector<Slot>(slots_.empty() ? 4 : slots_.size() * 2));
        for (Slot& s: was) {
            if (s.is) {
                slots_[place(s.at)] = std::move(s);
            }
        }
    }
};

namespace detail {

template <typename C>
concept MapLike = requires { typename C::mapped_type; };

template <typename C>
const auto& key_of(const typename C::value_type& v) noexcept
{
    if constexpr (MapLike<C>) {
        return v.first;
    }
    else {
        return v;
    }
}

}

// A std map or set `C`, of either kind, that may stand on another. In the order of `C`'s, if it has one.
template <typename C>
class OverKeyed {
    static constexpr bool MAP = detail::MapLike<C>;
    static constexpr bool SORTED = requires { typename C::key_compare; };
    template <typename X>
    struct Gone { using type = std::set<typename X::key_type, typename X::key_compare>; };
    template <typename X> requires (!requires { typename X::key_compare; })
    struct Gone<X> { using type = std::unordered_set<typename X::key_type, typename X::hasher, typename X::key_equal>; };
    using GoneSet = typename Gone<C>::type;

public:
    using key_type = typename C::key_type;
    using value_type = typename C::value_type;

    OverKeyed() = default;
    OverKeyed(C own): own_(std::move(own)) {}
    OverKeyed(OverKeyed&&) noexcept = default;
    OverKeyed& operator=(OverKeyed&&) noexcept = default;
    OverKeyed(const OverKeyed& of): base_(of.base_), own_(of.own_), gone_(of.gone_ ? std::make_unique<GoneSet>(*of.gone_) : nullptr), hidden_(of.hidden_) {}
    OverKeyed& operator=(const OverKeyed& of) { return *this = OverKeyed(of); }

    // `base` stands on nothing itself.
    static OverKeyed on(const OverKeyed& base)
    {
        assert(!base.base_);
        OverKeyed m;
        m.base_ = base.own_.empty() ? nullptr : &base.own_;
        return m;
    }

    size_t size() const noexcept { return own_.size() + (base_ ? base_->size() - hidden_ : 0); }
    bool empty() const noexcept { return size() == 0; }

    // The element with this key; none: null.
    template <typename K>
    const value_type* find(const K& key) const
    {
        if (const auto it = own_.find(key); it != own_.end()) {
            return &*it;
        }
        if (!base_ || (gone_ && gone_->contains(key))) {
            return nullptr;
        }
        const auto it = base_->find(key);
        return it == base_->end() ? nullptr : &*it;
    }
    template <typename K>
    bool contains(const K& key) const { return find(key); }
    template <typename K>
    size_t count(const K& key) const { return find(key) ? 1 : 0; }

    // A map's value; none: null, or the end.
    template <typename K>
    auto get(const K& key) const requires MAP
    {
        const value_type* const v = find(key);
        return v ? &v->second : nullptr;
    }
    template <typename K>
    const auto& at(const K& key) const requires MAP
    {
        const value_type* const v = find(key);
        assert(v);
        return v->second;
    }
    // One that is there, to be changed: the base's is laid on first.
    template <typename K>
    auto& change(const K& key) requires MAP
    {
        if (const auto it = own_.find(key); it != own_.end()) {
            return it->second;
        }
        const auto below = base_->find(key);
        assert(below != base_->end() && !(gone_ && gone_->contains(key)));
        hidden_++;
        return own_.emplace(below->first, laid_on(below->second)).first->second;
    }
    // One that is there or is made now, empty.
    auto& operator[](const key_type& key) requires MAP { return lay(key).first.second; }
    // The same as an element, to be changed, and whether it was made now: one lookup, if nothing is below.
    std::pair<value_type&, bool> lay(const key_type& key) requires MAP
    {
        const auto [it, fresh] = own_.try_emplace(key);
        if (fresh && base_ && !(gone_ && gone_->contains(key))) {
            if (const auto below = base_->find(key); below != base_->end()) {
                it->second = laid_on(below->second);
                hidden_++;
                return {*it, false};
            }
        }
        return {*it, fresh};
    }

    // Whether there was none.
    template <typename V>
    bool emplace(const key_type& key, V&& v) requires MAP
    {
        if (find(key)) {
            return false;
        }
        add(key, std::forward<V>(v));
        return true;
    }
    template <typename V>
    void insert_or_assign(const key_type& key, V&& v) requires MAP
    {
        if (const auto it = own_.find(key); it != own_.end()) {
            it->second = std::forward<V>(v);
            return;
        }
        if (find(key)) {
            hidden_++;
            own_.emplace(key, std::forward<V>(v));
            return;
        }
        add(key, std::forward<V>(v));
    }
    bool insert(const key_type& key) requires (!MAP)
    {
        if (find(key)) {
            return false;
        }
        if (gone_ && gone_->erase(key)) {
            hidden_--;                          // the base's is there again
            return true;
        }
        return own_.insert(key).second;
    }

    // Whether there was one.
    template <typename K>
    bool erase(const K& key)
    {
        const auto it = own_.find(key);
        const bool mine = it != own_.end(), below = base_ && !(gone_ && gone_->contains(key)) && base_->find(key) != base_->end();
        if (below) {
            if (!gone_) {
                gone_ = std::make_unique<GoneSet>();
            }
            gone_->insert(key_type(key));
            hidden_ += !mine;
        }
        if (mine) {
            own_.erase(it);
        }
        return mine || below;
    }
    // The value of one that goes.
    template <typename K>
    auto extract(const K& key) requires MAP
    {
        std::optional<typename C::mapped_type> out;
        if (const auto it = own_.find(key); it != own_.end()) {
            out.emplace(std::move(it->second));
        }
        else if (const auto v = get(key)) {
            out.emplace(laid_on(*v));
        }
        if (out) {
            erase(key);
        }
        return out;
    }
    // All of it, the base's too.
    void clear() noexcept
    {
        base_ = nullptr;
        own_.clear();
        gone_.reset();
        hidden_ = 0;
    }

    // Those that are not the base's, or not any more; and the keys of the base's that are gone.
    const C& own() const noexcept { return own_; }
    template <typename Fn>
    void each_gone(Fn&& fn) const
    {
        if (gone_) {
            for (const auto& k: *gone_) {
                if (!own_.contains(k)) {
                    fn(k);
                }
            }
        }
    }

    class const_iterator {
        using It = typename C::const_iterator;

    public:
        using value_type = OverKeyed::value_type;
        using difference_type = ptrdiff_t;
        using reference = const value_type&;
        using pointer = const value_type*;
        using iterator_category = std::conditional_t<SORTED, std::bidirectional_iterator_tag, std::forward_iterator_tag>;

        const_iterator() = default;
        reference operator*() const { return mine() ? *own_ : *below_; }
        pointer operator->() const { return &**this; }
        const_iterator& operator++()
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
        const_iterator operator++(int) { auto was = *this; ++*this; return was; }
        const_iterator& operator--() requires SORTED
        {
            It below = below_;
            bool some = false;
            if (of_->base_) {
                while (!some && below != of_->base_->begin()) {
                    --below;
                    some = !of_->hides(*below);
                }
            }
            if (own_ != of_->own_.begin() && (!some || of_->own_.key_comp()(detail::key_of<C>(*below), detail::key_of<C>(*std::prev(own_))))) {
                --own_;
            }
            else {
                below_ = below;
            }
            return *this;
        }
        const_iterator operator--(int) requires SORTED { auto was = *this; --*this; return was; }
        friend bool operator==(const const_iterator& a, const const_iterator& b) { return a.own_ == b.own_ && a.below_ == b.below_; }
        // With what find() gives: nothing is found at the end.
        friend bool operator==(const const_iterator& a, pointer found)
        {
            const bool end = a.own_ == a.of_->own_.end() && (!a.of_->base_ || a.below_ == a.of_->base_->end());
            return end ? !found : found == &*a;
        }

    private:
        friend class OverKeyed;
        const OverKeyed* of_{};
        It own_{}, below_{};            // the first ones that are not before the place

        const_iterator(const OverKeyed* of, It own, It below): of_(of), own_(own), below_(below) { pass(); }
        // Whether the next is our own.
        bool mine() const
        {
            if (!of_->base_ || below_ == of_->base_->end()) {
                return true;
            }
            if (own_ == of_->own_.end()) {
                return false;
            }
            if constexpr (SORTED) {
                return of_->own_.key_comp()(detail::key_of<C>(*own_), detail::key_of<C>(*below_));
            }
            else {
                return true;
            }
        }
        void pass()
        {
            if (of_->base_ && of_->hidden_) {
                while (below_ != of_->base_->end() && of_->hides(*below_)) {
                    ++below_;
                }
            }
        }
    };
    using iterator = const_iterator;
    const_iterator begin() const { return {this, own_.begin(), base_ ? base_->begin() : typename C::const_iterator{}}; }
    const_iterator end() const { return {this, own_.end(), base_ ? base_->end() : typename C::const_iterator{}}; }
    template <typename K>
    const_iterator lower_bound(const K& key) const requires SORTED
    {
        return {this, own_.lower_bound(key), base_ ? base_->lower_bound(key) : typename C::const_iterator{}};
    }
    template <typename K>
    const_iterator upper_bound(const K& key) const requires SORTED
    {
        return {this, own_.upper_bound(key), base_ ? base_->upper_bound(key) : typename C::const_iterator{}};
    }

    friend bool operator==(const OverKeyed& a, const OverKeyed& b)
    {
        if (a.size() != b.size()) {
            return false;
        }
        for (const auto& v: a) {
            const value_type* const there = b.find(detail::key_of<C>(v));
            if (!there || !(*there == v)) {
                return false;
            }
        }
        return true;
    }

private:
    const C* base_{};
    C own_;
    std::unique_ptr<GoneSet> gone_;     // keys of the base's that were erased; one may have come again
    size_t hidden_{};                   // of the base's: those that are gone or are another here

    bool hides(const value_type& below) const { return own_.contains(detail::key_of<C>(below)) || (gone_ && gone_->contains(detail::key_of<C>(below))); }

    template <typename V>
    auto& add(const key_type& key, V&& v)
    {
        return own_.emplace(key, std::forward<V>(v)).first->second;
    }
};

template <typename K, typename V, typename Less = std::less<K>>
using OverMap = OverKeyed<std::map<K, V, Less>>;
template <typename K, typename Less = std::less<K>>
using OverSet = OverKeyed<std::set<K, Less>>;
template <typename K, typename V, typename Hash = std::hash<K>>
using OverHashMap = OverKeyed<std::unordered_map<K, V, Hash>>;
template <typename K, typename Hash = std::hash<K>>
using OverHashSet = OverKeyed<std::unordered_set<K, Hash>>;

}
