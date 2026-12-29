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

// HeapStack and Deep (docs/heap-stack-design.md): the laws S1-S6. Each stack here has a limit: a recursion without an end is to
// fail a test, not to take the machine's memory.

#include <memoria/core/stack/stack.hpp>

#include <catch2/catch_test_macros.hpp>

#include <pthread.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace memoria;

namespace {

using IntOr = std::expected<int, std::string>;

struct Node {
    int value{};
    std::vector<std::unique_ptr<Node>> children;
};

std::unique_ptr<Node> random_tree(std::mt19937& rng, int size)
{
    auto root = std::make_unique<Node>();
    std::vector<Node*> all{root.get()};
    for (int i = 1; i < size; ++i) {
        // Near the last one: deep trees.
        Node* to = all[all.size() - 1 - rng() % std::min<size_t>(all.size(), 4)];
        to->children.push_back(std::make_unique<Node>(Node{int(rng() % 1000), {}}));
        all.push_back(to->children.back().get());
    }
    return root;
}

IntOr sum_plain(const Node& n, int bad)
{
    if (n.value == bad) return std::unexpected("bad " + std::to_string(n.children.size()));
    int sum = n.value;
    for (auto& c: n.children) {
        auto r = sum_plain(*c, bad);
        if (!r) return r;
        sum = sum * 31 % 100003 + *r;
    }
    return sum;
}

Deep<IntOr> sum_deep(HeapStack& stack, const Node& n, int bad)
{
    if (n.value == bad) co_return std::unexpected("bad " + std::to_string(n.children.size()));
    int sum = n.value;
    for (auto& c: n.children) {
        const int r = co_await co_await sum_deep(stack, *c, bad);
        sum = sum * 31 % 100003 + r;
    }
    co_return sum;
}

// Says when it comes and goes.
struct Mark {
    std::vector<int>& log;
    int n;
    Mark(std::vector<int>& l, int k): log(l), n(k) { log.push_back(k); }
    ~Mark() { log.push_back(-n); }
    Mark(const Mark&) = delete;
};

Deep<IntOr> marks(HeapStack& stack, std::vector<int>& log, int n, int last, bool fails)
{
    Mark a(log, n * 2);
    Mark b(log, n * 2 + 1);
    if (n == last) {
        if (fails) co_await IntOr(std::unexpected("end"));
        co_return n;
    }
    co_return co_await co_await marks(stack, log, n + 1, last, fails);
}

bool nested(const std::vector<int>& log)
{
    std::vector<int> open;
    for (int n: log) {
        if (n > 0) open.push_back(n);
        else if (open.empty() || open.back() != -n) return false;
        else open.pop_back();
    }
    return open.empty();
}

Deep<size_t> down(HeapStack& stack, size_t n)
{
    if (!n) co_return 0;
    const size_t r = co_await down(stack, n - 1);
    co_return r + 1;
}

Deep<void> count(HeapStack& stack, int n, int& to)
{
    ++to;
    if (n) co_await count(stack, n - 1, to);
}

template <typename F>
void on_small_stack(F f)
{
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    REQUIRE(pthread_attr_setstacksize(&attr, 128 * 1024) == 0);
    pthread_t t;
    REQUIRE(pthread_create(&t, &attr, [](void* p) -> void* { (*static_cast<F*>(p))(); return nullptr; }, &f) == 0);
    pthread_join(t, nullptr);
    pthread_attr_destroy(&attr);
}

}

TEST_CASE("heap stack: blocks stay where they are and keep what is in them", "[heap_stack]")
{
    std::mt19937 rng(7);
    for (size_t first: {size_t(0), size_t(40), size_t(1000), size_t(5000)}) {
        std::vector<std::byte> mine(first);
        HeapStack stack{std::span<std::byte>(mine).subspan(std::min<size_t>(first, 3))};    // not aligned
        struct Block { std::byte* at; size_t size; std::byte fill; };
        std::vector<Block> blocks;
        size_t used = 0;
        for (int i = 0; i < 40000; ++i) {
            const bool growing = (i / 5000) % 2 == 0;
            if (blocks.empty() || rng() % 10 < (growing ? 7u : 3u)) {
                const size_t size = rng() % 100 == 0 ? rng() % 100000 : rng() % 300;
                auto* p = static_cast<std::byte*>(stack.take(size));
                REQUIRE(p);
                REQUIRE(reinterpret_cast<uintptr_t>(p) % HeapStack::Align == 0);
                blocks.push_back({p, size, std::byte(rng())});
                std::memset(p, int(blocks.back().fill), size);
                used += size;
            }
            else {
                const Block b = blocks.back();
                REQUIRE(std::all_of(b.at, b.at + b.size, [&](std::byte x) { return x == b.fill; }));
                stack.give_back(b.at);
                blocks.pop_back();
                used -= b.size;
            }
            REQUIRE(stack.held() <= 8 * (used + 16 * blocks.size()) + 3 * HeapStack::FirstChunk);
        }
        while (!blocks.empty()) {
            stack.give_back(blocks.back().at);
            blocks.pop_back();
        }
        REQUIRE(stack.empty());
        REQUIRE(stack.held() <= 3 * HeapStack::FirstChunk);
    }
}

TEST_CASE("heap stack: the limit", "[heap_stack]")
{
    HeapStack stack({}, 20000);
    REQUIRE_FALSE(stack.take(20001));
    REQUIRE_FALSE(stack.take(SIZE_MAX - 8));
    REQUIRE(stack.empty());
    std::vector<void*> all;
    while (void* p = stack.take(100)) all.push_back(p);
    REQUIRE(all.size() > 120);
    REQUIRE(stack.held() <= 20000);
    for (; !all.empty(); all.pop_back()) stack.give_back(all.back());
    REQUIRE(stack.empty());

    // Without a word of the caller's there is one too.
    HeapStack usual;
    REQUIRE_FALSE(down(usual, SIZE_MAX).run());
    REQUIRE(usual.held() <= HeapStack::DefaultLimit);
    REQUIRE(usual.empty());
}

TEST_CASE("heap stack: a shallow walk allocates nothing", "[heap_stack]")
{
    alignas(16) std::byte first[4096];
    HeapStack stack(first, 0);
    REQUIRE(down(stack, 3).run() == 3u);
    REQUIRE(stack.held() == 0);
    REQUIRE_FALSE(down(stack, 1000).run());
    REQUIRE(stack.empty());
    REQUIRE(down(stack, 3).run() == 3u);
}

TEST_CASE("heap stack: objects", "[heap_stack]")
{
    std::vector<int> log;
    HeapStack stack;
    auto* a = stack.make<Mark>(log, 1);
    auto* b = stack.make<Mark>(log, 2);
    stack.drop(b);
    stack.drop(a);
    REQUIRE(log == std::vector<int>{1, 2, -2, -1});
    REQUIRE(stack.empty());
}

TEST_CASE("heap stack: a function gives what the recursion gives", "[heap_stack]")
{
    std::mt19937 rng(11);
    HeapStack stack;
    int errors = 0;
    for (int i = 0; i < 300; ++i) {
        auto tree = random_tree(rng, 1 + int(rng() % 400));
        const int bad = i % 2 ? int(rng() % 1000) : -1;
        auto want = sum_plain(*tree, bad);
        auto got = sum_deep(stack, *tree, bad).run();
        REQUIRE(got);
        REQUIRE(*got == want);
        REQUIRE(stack.empty());
        errors += !want;
    }
    REQUIRE(errors > 10);
}

TEST_CASE("heap stack: what was made last is destroyed first", "[heap_stack]")
{
    std::vector<int> log;
    HeapStack stack({}, 100000);
    auto r = marks(stack, log, 1, 50, false).run();
    REQUIRE(r);
    REQUIRE(*r == 50);
    REQUIRE(nested(log));

    log.clear();
    r = marks(stack, log, 1, 50, true).run();
    REQUIRE(r);
    REQUIRE(r->error() == "end");
    REQUIRE(log.size() == 200);
    REQUIRE(nested(log));

    // The limit in the middle: all that was begun is undone.
    log.clear();
    REQUIRE_FALSE(marks(stack, log, 1, 1000000, false).run());
    REQUIRE(log.size() > 200);
    REQUIRE(nested(log));
    REQUIRE(stack.empty());

    int n = 0;
    REQUIRE(count(stack, 10, n).run());
    REQUIRE(n == 11);
    REQUIRE_FALSE(count(stack, 1000000, n).run());
}

TEST_CASE("heap stack: the system's stack does not grow with the depth", "[heap_stack]")
{
    std::optional<size_t> deep, over{1};
    std::string error;
    on_small_stack([&] {
        HeapStack large({}, size_t(512) << 20);
        deep = down(large, 1000000).run();
        HeapStack small({}, size_t(32) << 20);
        over = down(small, 1000000).run();          // undone from as deep
        std::vector<int> log;
        error = marks(large, log, 1, 300000, true).run()->error();       // and ended from there
        error += nested(log) ? "" : ", in another order";
    });
    REQUIRE(deep == 1000000u);
    REQUIRE_FALSE(over);
    REQUIRE(error == "end");
}

namespace {

// Walks by itself in its destructor, on the same stack.
struct Walks {
    HeapStack& stack;
    int& done;
    ~Walks()
    {
        auto r = down(stack, 5).run();
        done += r && *r == 5;
    }
};

Deep<int> with_walks(HeapStack& stack, int& done, int n)
{
    Walks w{stack, done};
    if (!n) co_return 0;
    const int r = co_await with_walks(stack, done, n - 1);
    const auto within = down(stack, 7).run();       // and in the middle
    co_return r + (within && *within == 7 ? 1 : 0);
}

}

TEST_CASE("heap stack: a walk within a walk", "[heap_stack]")
{
    int done = 0;
    HeapStack stack({}, 60000);
    auto r = with_walks(stack, done, 20).run();
    REQUIRE(r == 20);
    REQUIRE(done == 21);
    REQUIRE(stack.empty());

    // At the limit the destructors' walks may have no room; nothing is lost by it.
    REQUIRE_FALSE(with_walks(stack, done, 1000000).run());
    REQUIRE(stack.empty());
    REQUIRE(down(stack, 5).run() == 5u);
}

namespace {

struct Counts {
    int calls{};
    Deep<int> leaf(HeapStack&, int v) { ++calls; co_return v; }
    Deep<int> in_if(HeapStack& s, bool b)
    {
        if (b) co_return co_await leaf(s, 1);
        co_return 0;
    }
    Deep<int> in_loop(HeapStack& s, int n)
    {
        int k = 0;
        for (int i = 0; i < n; ++i) k += co_await leaf(s, 1);
        while (k < 2 * n) {
            const int more = co_await leaf(s, 1);
            k += more;
        }
        co_return k;
    }
    Deep<int> two(HeapStack& s)
    {
        const int r = co_await leaf(s, 3) * 10 + co_await leaf(s, 4);
        co_return r;
    }
    Deep<int> held(HeapStack& s)
    {
        auto first = leaf(s, 1);
        auto second = leaf(s, 2);                 // above the one that ends before it
        const int a = co_await std::move(first);
        const int b = co_await std::move(second);
        co_return a * 10 + b;
    }
};

}

// GCC 16.2 makes a call that stands in a branch not taken of ?:, && and || (scripts/check-deep.py). These forms are right.
TEST_CASE("heap stack: calls are made as written", "[heap_stack]")
{
    HeapStack s({}, 100000);
    Counts c;
    REQUIRE(c.in_if(s, false).run() == 0);
    REQUIRE(c.calls == 0);
    REQUIRE(c.in_if(s, true).run() == 1);
    REQUIRE(c.calls == 1);
    REQUIRE(c.in_loop(s, 3).run() == 6);
    REQUIRE(c.calls == 7);
    REQUIRE(c.two(s).run() == 34);
    REQUIRE(c.calls == 9);
    REQUIRE(c.held(s).run() == 12);
    REQUIRE(c.calls == 11);
}

namespace {

// An expected of its own, as Logos has one.
template <typename T>
struct Own: std::expected<T, std::string> {
    using std::expected<T, std::string>::expected;
};
Deep<Own<int>> own(HeapStack& stack, int n, int bad)
{
    if (n == bad) co_return std::unexpected("bad");
    if (n == 0) co_return 0;
    const int below = co_await co_await own(stack, n - 1, bad);
    co_return below + 1;
}

int64_t sum_of(const Node& n)
{
    int64_t sum = n.value;
    for (auto& c: n.children) sum += sum_of(*c);
    return sum;
}
// A tree's sum, a loop with its frames in the heap; none: they do not fit.
std::optional<int64_t> sum_by_loop(const Node& root, size_t limit = HeapStack::DefaultLimit)
{
    struct Part {
        const Node* of;
        size_t next;
    };
    HeapFrames<Part> in(limit);
    int64_t sum = 0;
    if (!in.push(&root, size_t(0))) return std::nullopt;
    while (!in.empty()) {
        auto& at = in.top();
        if (at.next == 0) sum += at.of->value;
        if (at.next == at.of->children.size()) in.pop();
        else if (!in.push(at.of->children[at.next++].get(), size_t(0))) return std::nullopt;
    }
    return sum;
}

}

TEST_CASE("heap stack: an expected of another class ends a function as well", "[heap_stack]")
{
    HeapStack stack;
    REQUIRE(own(stack, 1000, -1).run()->value() == 1000);
    REQUIRE(own(stack, 1000, 7).run()->error() == "bad");
}

TEST_CASE("heap stack: a loop with its frames", "[heap_stack]")
{
    std::mt19937 rng(12);
    for (int i = 0; i < 200; ++i) {
        auto tree = random_tree(rng, 1 + int(rng() % 400));
        REQUIRE(sum_by_loop(*tree) == sum_of(*tree));
    }
    // What is left at the end is destroyed, the last one first.
    std::vector<int> log;
    {
        HeapFrames<std::unique_ptr<Mark>> in;
        for (int i = 1; i <= 100; i++) REQUIRE(in.push(std::make_unique<Mark>(log, i)));
        in.pop();
        REQUIRE(in.top()->n == 99);
    }
    REQUIRE(nested(log));
    // The limit.
    HeapFrames<int> small(5000);
    int n = 0;
    while (small.push(n)) n++;
    REQUIRE(n > 100);
    REQUIRE(small.top() == n - 1);
}
