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

// The errors of HeapStack and Deep (core/stack/stack.hpp): as meta_errors.cpp, each test unit.heap_stack.error.N compiles this
// file with -DSTACK_ERROR=N and expects the message.

#include <memoria/core/stack/stack.hpp>

using namespace memoria;

struct alignas(64) Wide { int a; };

#if STACK_ERROR == 1
Deep<int> f(int n) { co_return n; }
#elif STACK_ERROR == 2
Deep<int> f(HeapStack&, std::expected<int, int> e) { co_return co_await e; }
#elif STACK_ERROR == 3
Wide* f(HeapStack& s) { return s.make<Wide>(); }
#elif STACK_ERROR == 4
void f(HeapStack& s);
Deep<int> g(HeapStack&, int n) { co_return n; }
void h(HeapStack& s) { g(s, 1); }
#else
Deep<std::expected<int, int>> f(HeapStack&, std::expected<int, int> e) { co_return co_await e; }
#endif
