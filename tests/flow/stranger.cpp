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

// The stranger: an executor of nodes with nothing of the engine's process but a shared
// memory, at an address of its own.
//   flow_stranger FD SIZE THEIRS    commands on stdin, replies on stdout; THEIRS: the engine's address

#include "stranger.hpp"

#include <memoria/flow/node.hpp>

#include <cstdio>
#include <cstdlib>
#include <sys/mman.h>
#include <unistd.h>

using namespace memoria::flow;
using flow_test::Command;
using flow_test::Reply;

int main(int argc, char** argv)
{
    if (argc != 4) {
        return 2;
    }
    const int fd = std::atoi(argv[1]);
    const size_t size = std::strtoull(argv[2], nullptr, 10);
    void* theirs = reinterpret_cast<void*>(std::strtoull(argv[3], nullptr, 10));
    // The engine's address taken first, so that this map cannot be there.
    mmap(theirs, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    void* m = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        return 3;
    }
    auto* base = static_cast<uint8_t*>(m);

    std::unique_ptr<Node> node;
    Command c;
    while (read(0, &c, sizeof c) == ssize_t(sizeof c)) {
        Reply r{0, 0, uint64_t(base)};
        const std::span<uint8_t> image(base + c.at, c.size);
        auto fail = [](const auto& e) { std::fprintf(stderr, "stranger: %s\n", memoria::to_string(e.error()).c_str()); };
        switch (c.what) {
            case Command::node:
                if (auto n = make_node(image)) {
                    node = std::move(*n);
                    r.ok = 1;
                }
                else {
                    fail(n);
                }
                break;
            case Command::push:
                if (auto v = BatchView::open(image)) {
                    r.ok = bool(node->push(c.port, *v));
                }
                break;
            case Command::finish:
                r.ok = bool(node->finish(c.port));
                break;
            case Command::pull:
                if (auto f = Frame::open(image)) {
                    if (auto more = node->pull(*f)) {
                        r.ok = 1;
                        r.more = *more;
                    }
                    else {
                        fail(more);
                    }
                }
                break;
            case Command::reset:
                node->reset();
                r.ok = 1;
                break;
        }
        if (write(1, &r, sizeof r) != ssize_t(sizeof r)) {
            return 4;
        }
    }
    return 0;
}
