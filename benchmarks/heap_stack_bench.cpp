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

// What a call costs with its frame in a HeapStack (docs/heap-stack-design.md, 5): the same walks as plain recursion, as Deep
// functions, and by hand with HeapStack::make and drop. Instructions a level, by the counter of the process.
//
//   heap_stack_bench

#include <memoria/core/stack/stack.hpp>

#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cstdio>
#include <string>
#include <vector>

using namespace memoria;

namespace {

struct Node {
    int value;
    std::vector<Node> children;
};

using R = std::expected<int, std::string>;

[[gnu::noinline]] R plain(const Node& n)
{
    int sum = n.value;
    for (const Node& c: n.children) {
        auto r = plain(c);
        if (!r) return r;
        sum += *r;
    }
    return sum;
}

Deep<R> deep(HeapStack& stack, const Node& n)
{
    int sum = n.value;
    for (const Node& c: n.children) sum += co_await co_await deep(stack, c);
    co_return sum;
}

struct Frame {
    Frame* up;
    const Node* n;
    size_t next;
    int sum;
};

[[gnu::noinline]] R by_hand(HeapStack& stack, const Node& root)
{
    Frame* f = stack.make<Frame>(nullptr, &root, size_t(0), root.value);
    while (f) {
        if (f->next < f->n->children.size()) {
            const Node& c = f->n->children[f->next++];
            f = stack.make<Frame>(f, &c, size_t(0), c.value);
            continue;
        }
        const int sum = f->sum;
        Frame* up = f->up;
        stack.drop(f);
        if (!up) return sum;
        up->sum += sum;
        f = up;
    }
    return std::unexpected("no memory");
}

Node chain(int depth)
{
    Node n{1, {}};
    for (int i = 1; i < depth; ++i) {
        Node up{1, {}};
        up.children.push_back(std::move(n));
        n = std::move(up);
    }
    return n;
}

Node bushy(int depth, int width)
{
    Node n{1, {}};
    if (depth > 1)
        for (int i = 0; i < width; ++i) n.children.push_back(bushy(depth - 1, width));
    return n;
}

int counter = -1;

template <typename F>
double instructions(int times, F&& f)
{
    f();
    ioctl(counter, PERF_EVENT_IOC_RESET, 0);
    ioctl(counter, PERF_EVENT_IOC_ENABLE, 0);
    for (int i = 0; i < times; ++i) f();
    ioctl(counter, PERF_EVENT_IOC_DISABLE, 0);
    long long n = 0;
    if (read(counter, &n, sizeof n) != sizeof n) return -1;
    return double(n) / times;
}

}

int main()
{
    perf_event_attr attr{};
    attr.type = PERF_TYPE_HARDWARE;
    attr.size = sizeof attr;
    attr.config = PERF_COUNT_HW_INSTRUCTIONS;
    attr.disabled = 1;
    attr.exclude_kernel = 1;
    counter = int(syscall(SYS_perf_event_open, &attr, 0, -1, -1, 0));
    if (counter < 0) {
        std::puts("no instruction counter here");
        return 1;
    }

    std::printf("%-28s %10s %10s %10s   instructions a node\n", "", "recursion", "Deep", "by hand");
    const auto say = [](const char* name, const Node& n) {
        int nodes = 0, sink = 0;
        nodes = *plain(n);          // each value is 1
        const int times = 200000 / nodes + 10;
        const auto with_stack = [&](auto f) {
            return instructions(times, [&] {
                alignas(16) std::byte first[2048];
                HeapStack stack(first);
                sink += f(stack);
            }) / nodes;
        };
        const double a = instructions(times, [&] { sink += *plain(n); }) / nodes;
        const double b = with_stack([&](HeapStack& s) { return **deep(s, n).run(); });
        const double c = with_stack([&](HeapStack& s) { return *by_hand(s, n); });
        std::printf("%-28s %10.1f %10.1f %10.1f%s\n", name, a, b, c, sink ? "" : "!");
    };
    say("one node", chain(1));
    say("4 in one another", chain(4));
    say("1000 in one another", chain(1000));
    say("6 levels of 5", bushy(6, 5));
    return 0;
}
