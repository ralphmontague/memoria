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

// A stack in the heap, for walks that go as deep as their data (docs/heap-stack-design.md). The standard library alone is needed
// here, C++23: Writ (Logos) can have this file as it is.

#include <algorithm>
#include <cassert>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <variant>

#if defined(__SANITIZE_ADDRESS__)
#define MEMORIA_HEAP_STACK_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define MEMORIA_HEAP_STACK_ASAN 1
#endif
#endif
#ifdef MEMORIA_HEAP_STACK_ASAN
#include <sanitizer/asan_interface.h>
#endif

namespace memoria {

class HeapStack;
template <typename T> class Deep;

namespace detail {

// Takes what is a std::expected, or a class of its own made of one.
template <typename V, typename E>
void as_expected(const std::expected<V, E>&);

// What a function in progress is known by, whatever it returns.
struct DeepFrame {
    HeapStack* stack;
    DeepFrame* caller{};
    DeepFrame** owner{};              // the Deep that has it
    std::coroutine_handle<> self{};
};

}

// Memory that is given back in the opposite order of its taking. A block stays where it is till then.
class HeapStack {
    struct Chunk {
        Chunk* below;
        Chunk* above;                 // kept for the next time
        std::byte* at;                // where the blocks in it end, while there are chunks in use above
        std::byte* end;
        std::byte* begin() noexcept { return reinterpret_cast<std::byte*>(this + 1); }
    };

public:
    static constexpr size_t Align = 16;                      // of each block
    static constexpr size_t FirstChunk = 4096, LargestChunk = size_t(1) << 20;
    static constexpr size_t DefaultLimit = size_t(64) << 20;
    static constexpr size_t NoLimit = SIZE_MAX;              // to be asked for: a recursion without an end takes all the memory there is

    // `first`: memory to begin with, of the caller's. `limit`: bytes of the heap.
    explicit HeapStack(std::span<std::byte> first = {}, size_t limit = DefaultLimit) noexcept: limit_(limit)
    {
        void* p = first.data();
        size_t size = first.size();
        if (p && std::align(Align, sizeof(Chunk) + Align, p, size)) {
            lent_ = new (p) Chunk{nullptr, nullptr, nullptr, static_cast<std::byte*>(p) + size / Align * Align};
            enter(lent_, lent_->begin());
            poison(at_, end_);
        }
    }
    HeapStack(const HeapStack&) = delete;
    HeapStack& operator=(const HeapStack&) = delete;
    ~HeapStack()
    {
        assert(empty());
        Chunk* c = chunk_;
        while (c && c->below) c = c->below;
        if (c && c == lent_) {
            unpoison(c->begin(), c->end);
            c = c->above;
        }
        release(c);
    }

    // Null: past the limit, or there is no memory.
    void* take(size_t size) noexcept
    {
        if (size > SIZE_MAX / 2) [[unlikely]] return nullptr;
        size = (size + !size + Align - 1) & ~(Align - 1);    // two blocks have two addresses, those of no bytes too
        if (size > size_t(end_ - at_)) [[unlikely]] return grow(size);
        unpoison(at_, at_ + size);
        return std::exchange(at_, at_ + size);
    }

    // The last one that was taken and is there.
    void give_back(void* block) noexcept
    {
        auto* p = static_cast<std::byte*>(block);
        if (unwinding_) [[unlikely]] return;                 // all of it at once, then
        assert(p >= chunk_->begin() && p < at_);
        poison(p, at_);
        at_ = p;
        if (p == floor_) [[unlikely]] step_down();
    }

    // An object in it; null as above.
    template <typename T, typename... A>
    T* make(A&&... a) noexcept(std::is_nothrow_constructible_v<T, A...>)
    {
        static_assert(alignof(T) <= Align, "HeapStack: a block is aligned to 16 bytes, and this type wants more");
        void* p = take(sizeof(T));
        return p ? ::new (p) T(std::forward<A>(a)...) : nullptr;
    }
    template <typename T>
    void drop(T* last) noexcept
    {
        std::destroy_at(last);
        give_back(last);
    }

    bool empty() const noexcept { return !chunk_ || (!chunk_->below && at_ == chunk_->begin()); }
    size_t held() const noexcept { return held_; }           // of the heap

private:
    template <typename> friend class Deep;

    std::byte* at_{};
    std::byte* end_{};
    std::byte* floor_{};              // given back, the chunk is empty, and there is one below
    Chunk* chunk_{};
    Chunk* lent_{};
    size_t held_{}, limit_;
    detail::DeepFrame* running_{};    // the function to go on with; none: the outermost has ended, or
    detail::DeepFrame* stuck_{};      // this one, for whose call there is no room
    bool unwinding_{};

    void enter(Chunk* c, std::byte* at) noexcept
    {
        chunk_ = c;
        at_ = at;
        end_ = c->end;
        floor_ = c->below ? c->begin() : nullptr;
    }

    [[gnu::noinline]] void* grow(size_t size) noexcept
    {
        Chunk* c = chunk_ ? chunk_->above : nullptr;
        if (c && size_t(c->end - c->begin()) < size) {
            release(c);
            c = chunk_->above = nullptr;
        }
        if (!c) {
            const size_t least = size + sizeof(Chunk), left = limit_ - held_;
            if (least > left) return nullptr;
            const size_t twice = !chunk_ || chunk_ == lent_ ? FirstChunk : std::min(LargestChunk, bytes(chunk_) * 2);
            const size_t want = std::max(least, std::min(twice, left)) / Align * Align;
            void* m = std::malloc(want);
            if (!m) return nullptr;
            held_ += want;
            c = ::new (m) Chunk{chunk_, nullptr, nullptr, static_cast<std::byte*>(m) + want};
            poison(c->begin(), c->end);
            if (chunk_) chunk_->above = c;
        }
        if (chunk_) chunk_->at = at_;
        enter(c, c->begin() + size);
        unpoison(c->begin(), at_);
        return c->begin();
    }
    // The chunk that is left stays for the next time, unless one block made it large; those above it go.
    [[gnu::noinline]] void step_down() noexcept
    {
        Chunk* left = chunk_;
        Chunk* to = left->below;
        if (bytes(left) > (to == lent_ ? FirstChunk : std::min(LargestChunk, bytes(to) * 2))) {
            to->above = nullptr;
            release(left);
        }
        else release(std::exchange(left->above, nullptr));
        enter(to, to->at);
    }

    // The blocks from this one on.
    void give_back_from(void* block) noexcept
    {
        auto* p = static_cast<std::byte*>(block);
        while (p < chunk_->begin() || p >= chunk_->end) {
            poison(chunk_->begin(), at_);
            step_down();
        }
        give_back(p);
    }

    static size_t bytes(Chunk* c) noexcept { return size_t(c->end - reinterpret_cast<std::byte*>(c)); }
    void release(Chunk* c) noexcept
    {
        while (c) {
            Chunk* next = c->above;
            held_ -= bytes(c);
            unpoison(c->begin(), c->end);
            std::free(c);
            c = next;
        }
    }
    static void poison([[maybe_unused]] std::byte* from, [[maybe_unused]] std::byte* to) noexcept
    {
#ifdef MEMORIA_HEAP_STACK_ASAN
        ASAN_POISON_MEMORY_REGION(from, size_t(to - from));
#endif
    }
    static void unpoison([[maybe_unused]] std::byte* from, [[maybe_unused]] std::byte* to) noexcept
    {
#ifdef MEMORIA_HEAP_STACK_ASAN
        ASAN_UNPOISON_MEMORY_REGION(from, size_t(to - from));
#endif
    }
};

// The frames of a walk that is a loop: it looks at the last one, puts another on it, takes it off. A shallow walk allocates
// nothing. C++26 fills a local with zeros where nothing is written: declare it `[[indeterminate]] HeapFrames<F> in;`.
template <typename F>
class HeapFrames {
    struct Node {
        Node* below;
        F frame;
    };

public:
    explicit HeapFrames(size_t limit = HeapStack::DefaultLimit) noexcept: stack_(std::span<std::byte>(first_), limit) {}
    ~HeapFrames() { while (last_) pop(); }

    // False: past the limit, or there is no memory.
    template <typename... A>
    [[nodiscard]] bool push(A&&... a)
    {
        Node* n = stack_.template make<Node>(last_, F{std::forward<A>(a)...});
        if (!n) [[unlikely]] return false;
        last_ = n;
        return true;
    }
    void pop() noexcept { stack_.drop(std::exchange(last_, last_->below)); }
    F& top() noexcept { return last_->frame; }
    bool empty() const noexcept { return !last_; }

private:
    alignas(HeapStack::Align) std::byte first_[64 + 8 * ((sizeof(Node) + HeapStack::Align - 1) / HeapStack::Align * HeapStack::Align)];
    HeapStack stack_;
    Node* last_{};
};

// The result of a function whose frame is in a HeapStack, its first parameter (the first after the object, for a member):
//
//   Deep<Expected<int>> depth_of(HeapStack& stack, const Node& n)
//   {
//       int most = 0;
//       for (const Node& c: n.children) most = std::max(most, co_await co_await depth_of(stack, c));
//       co_return most + 1;
//   }
//   std::optional<Expected<int>> r = depth_of(stack, root).run();    // none: the stack's limit was reached
//
// `co_await` of a call runs it, and gives what it returns; of an Expected, its value, or it ends the function with the error.
//
// No `co_await` after `?`, `&&` or `||` in a statement: GCC 16.2 makes the call of the branch that is not taken, in `co_return`
// and in the conditions of `while` and `for`, and the recursion has no end. Use `if`. scripts/check-deep.py looks for them.
template <typename T>
class [[nodiscard("a Deep function does nothing before `co_await` or run()")]] Deep {
    struct Place { HeapStack* stack; std::byte* end; };      // before a frame
    static constexpr size_t Head = HeapStack::Align;
    static_assert(sizeof(Place) <= Head);
    using Value = std::conditional_t<std::is_void_v<T>, std::monostate, T>;

    template <typename X>
    static constexpr bool is_expected = requires (const X& x) { detail::as_expected(x); };

    struct Result: detail::DeepFrame {
        std::optional<Value> value;
        template <typename V = T>
        void return_value(V&& v) { value.emplace(std::forward<V>(v)); }
    };
    struct NoResult: detail::DeepFrame {
        std::optional<Value> value;
        void return_void() { value.emplace(); }
    };

public:
    struct promise_type: std::conditional_t<std::is_void_v<T>, NoResult, Result> {
        template <typename... A>
        explicit promise_type(HeapStack& s, A&&...) noexcept { begin(s); }
        template <typename S, typename... A>
            requires (!std::same_as<std::remove_cvref_t<S>, HeapStack>)
        promise_type(S&&, HeapStack& s, A&&...) noexcept { begin(s); }

        template <typename... A>
        static void* operator new(size_t size, HeapStack& s, A&&...) noexcept { return place(size, s); }
        template <typename S, typename... A>
            requires (!std::same_as<std::remove_cvref_t<S>, HeapStack>)
        static void* operator new(size_t size, S&&, HeapStack& s, A&&...) noexcept { return place(size, s); }
        static void* operator new(size_t) noexcept
        {
            static_assert(sizeof(T*) == 0, "a function that returns Deep takes a HeapStack& as its first parameter: its frame is made there");
            return nullptr;
        }
        static void operator delete(void* frame) noexcept
        {
            auto* p = static_cast<std::byte*>(frame) - Head;
            reinterpret_cast<Place*>(p)->stack->give_back(p);
        }
        static Deep get_return_object_on_allocation_failure() noexcept { return Deep(nullptr); }
        Deep get_return_object() noexcept { return Deep(this); }

        std::suspend_always initial_suspend() noexcept { return {}; }
        auto final_suspend() noexcept
        {
            struct Ends: std::suspend_always {
                void await_suspend(std::coroutine_handle<promise_type> h) noexcept { h.promise().end(); }
            };
            return Ends{};
        }
        void unhandled_exception() noexcept { std::abort(); }

        // A call.
        template <typename U>
        auto await_transform(Deep<U>&& callee) noexcept
        {
            struct Calls {
                Deep<U>& callee;
                bool await_ready() const noexcept { return false; }
                void await_suspend(std::coroutine_handle<promise_type> h) noexcept
                {
                    promise_type& me = h.promise();
                    if (!callee.frame_) {
                        me.stack->stuck_ = &me;
                        me.stack->running_ = nullptr;
                        return;
                    }
                    callee.frame_->caller = &me;
                    me.stack->running_ = callee.frame_;
                }
                U await_resume() { return callee.take(); }
            };
            return Calls{callee};
        }
        // The value, or this function ends.
        template <typename E>
            requires is_expected<std::remove_cvref_t<E>>
        auto await_transform(E&& e) noexcept
        {
            using X = std::remove_cvref_t<E>;
            static_assert(is_expected<Value>, "co_await of an Expected ends the function with its error, and this Deep function returns no Expected");
            struct Tries {
                E&& e;
                bool await_ready() const noexcept { return e.has_value(); }
                void await_suspend(std::coroutine_handle<promise_type> h) noexcept
                {
                    promise_type& me = h.promise();
                    if constexpr (is_expected<Value>) me.value.emplace(std::unexpected(std::forward<E>(e).error()));
                    me.end();
                }
                typename X::value_type await_resume()
                {
                    if constexpr (!std::is_void_v<typename X::value_type>) return *std::forward<E>(e);
                }
            };
            return Tries{std::forward<E>(e)};
        }

    private:
        void begin(HeapStack& s) noexcept
        {
            this->stack = &s;
            this->self = std::coroutine_handle<promise_type>::from_promise(*this);
        }
        void end() noexcept { this->stack->running_ = this->caller; }
        static void* place(size_t size, HeapStack& s) noexcept
        {
            auto* p = static_cast<std::byte*>(s.take(size + Head));
            if (!p) return nullptr;
            ::new (p) Place{&s, s.at_};
            return p + Head;
        }
    };

    Deep(const Deep&) = delete;
    Deep& operator=(const Deep&) = delete;
    ~Deep() { if (frame_) frame_->self.destroy(); }

    // The outermost call, from a plain function. None (false, of a function that returns nothing): there was no room for all of
    // it in the stack, and it is undone.
    auto run() &&
    {
        std::optional<Value> r;
        if (frame_) {
            HeapStack& s = *frame_->stack;
            auto* const was = std::exchange(s.running_, frame_);     // a walk that is in a function of another one
            while (s.running_) s.running_->self.resume();
            if (auto* last = std::exchange(s.stuck_, nullptr)) unwind(s, last);
            else r = std::move(static_cast<promise_type*>(frame_)->value);
            s.running_ = was;
        }
        if constexpr (std::is_void_v<T>) return r.has_value();
        else return r;
    }

private:
    template <typename> friend class Deep;
    detail::DeepFrame* frame_;

    explicit Deep(promise_type* p) noexcept: frame_(p) { if (p) p->owner = &frame_; }
    // What the call has returned. Its frame goes at once: were it left to the end of the caller's expression, a caller that ends
    // there with an error would keep it, and its own caller that one, and all of them would be destroyed one within another.
    T take()
    {
        struct Leaves {
            Deep& callee;
            ~Leaves()
            {
                auto* p = static_cast<std::byte*>(callee.frame_->self.address()) - Head;
                auto* place = reinterpret_cast<Place*>(p);
                if (place->end != place->stack->at_) return;         // there is one above it, held by a variable
                std::exchange(callee.frame_, nullptr)->self.destroy();
            }
        } leaves{*this};
        if constexpr (!std::is_void_v<T>) return *std::move(static_cast<promise_type*>(frame_)->value);
    }
    // From the last to the outermost, each by itself: one that is destroyed destroys the call that it waits for, and so on.
    static void unwind(HeapStack& s, detail::DeepFrame* last) noexcept
    {
        void* outermost{};
        const bool within = std::exchange(s.unwinding_, true);   // a walk of its own in a destructor of what is unwound
        while (last) {
            auto* f = std::exchange(last, last->caller);
            outermost = static_cast<std::byte*>(f->self.address()) - Head;
            *f->owner = nullptr;
            f->self.destroy();
        }
        s.unwinding_ = within;
        if (!within) s.give_back_from(outermost);
    }
};

}
