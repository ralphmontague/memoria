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

#include <catch2/catch_test_macros.hpp>

#include <csignal>
#include <cstdint>
#include <sys/resource.h>

// No file of this process is written past `bytes`, as if the disk were full, or had a place that takes no writes.
struct Full {
    rlimit was{};
    Full()
    {
        std::signal(SIGXFSZ, SIG_IGN);
        REQUIRE(::getrlimit(RLIMIT_FSIZE, &was) == 0);
    }
    ~Full() { room(); }
    void at(uint64_t bytes) const { set(bytes); }
    void room() const { set(was.rlim_cur); }
    void set(rlim_t n) const
    {
        const rlimit to{n, was.rlim_max};
        (void)::setrlimit(RLIMIT_FSIZE, &to);
    }
};
