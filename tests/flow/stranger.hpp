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

// What crosses to the stranger besides the shared memory (docs/flow-design.md, 4): numbers.

#pragma once

#include <cstdint>

namespace flow_test {

struct Command {
    enum: uint64_t { node, push, finish, pull, reset };
    uint64_t what;
    uint64_t port;
    uint64_t at;       // an image's place in the shared memory
    uint64_t size;
};

struct Reply {
    uint64_t ok;       // else the node refused
    uint64_t more;     // of a pull
    uint64_t base;     // where the stranger has the memory: not where the engine has it
};

}
